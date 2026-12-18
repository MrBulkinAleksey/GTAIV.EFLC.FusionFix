#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>
#include "dxrscene.hpp"
#include "dxremittercluster.hpp"

namespace DxrReflections
{
    // Geometry proposals only. Visibility, animated UVs and radiance are evaluated at the hit.
    class NeeCache
    {
    public:
        static constexpr size_t Capacity = 4096;
        struct Triangle
        {
            float p[3], gain;
            float u[3], area;
            float v[3], radius;
        };
        static_assert(sizeof(Triangle) == 48);

    private:
        uint64_t revision{};
        float anchor[3]{};
        bool valid{}, populated{}, limited{};
        uint64_t dataVersion = 1;
        std::vector<uint16_t> gains;
        std::vector<std::pair<float, size_t>> ranked;

    public:
        struct Data
        {
            uint32_t cells[1024][4]; // 1-based indices
        } data{};
        static_assert(sizeof(Data) == 16384);
        Triangle triangles[Capacity]{};
        uint32_t bands[1024]{}; // four 8-bit height masks per tile

        uint64_t DataVersion() const { return dataVersion; }

        void Clear()
        {
            if (populated)
            {
                std::memset(data.cells, 0, sizeof(data.cells));
                std::memset(bands,0,sizeof(bands));
                populated = false;
                ++dataVersion;
            }
            valid = false;
        }

        template<class Gain>
        void Prepare(const DxrScene::Scene& scene, const float* grid, float eyeZ, Gain gain, bool limit=false)
        {
            const auto& signs = scene.Signs();
            const auto& geometry = scene.EmitterTriangles();
            const float z = std::floor(eyeZ / 16.0f) * 16.0f + 8.0f;
            bool dirty = !valid || limited!=limit || revision != scene.EmitterRevision() ||
                anchor[0] != grid[0] || anchor[1] != grid[1] || anchor[2] != z;
            gains.resize(signs.size());
            for (size_t i = 0; i < signs.size(); ++i)
            {
                if (!signs[i].triangleCount) continue;
                const float g = gain(signs[i]);
                const auto q = uint16_t(g > 0 ? (std::min)(8.0f, g) * 64 + 0.5f : 0);
                dirty |= gains[i] != q;
                gains[i] = q;
            }
            if (!dirty) return;
            Clear();
            revision = scene.EmitterRevision();
            limited=limit;
            anchor[0] = grid[0];
            anchor[1] = grid[1];
            anchor[2] = z;
            ranked.clear();
            for (size_t i = 0; i < signs.size(); ++i)
            {
                const auto& b = signs[i];
                if (!b.triangleCount || !gains[i]) continue;
                const float x = b.center[0] - grid[0] - 192, y = b.center[1] - grid[1] - 192;
                const float dz = b.center[2] - z;
                const float d2 = x*x + y*y + dz*dz;
                if (d2 < 160*160)
                    ranked.emplace_back(-gains[i] * b.radius*b.radius / (1 + d2), i);
            }
            std::sort(ranked.begin(), ranked.end());
            float scores[1024][4]{};
            uint32_t count = 0, distant = 0;
            for (const auto& entry : ranked)
            {
                const auto& b = signs[entry.second];
                const bool distantGuide=limit && std::abs(b.center[2]-z)>24.f+b.radius;
                for (size_t j = 0; j < b.triangleCount && count < Capacity; ++j)
                {
                    if (distantGuide && distant>=Capacity/8) break;
                    distant+=distantGuide;
                    const auto& src = geometry[b.firstTriangle + j];
                    auto& dst = triangles[count];
                    dst = { {}, gains[entry.second] / 64.0f, {}, src.Area(), {}, 0 };
                    float center[3], r2[3]{};
                    for (int a = 0; a < 3; ++a)
                    {
                        dst.p[a] = src.p[a];
                        dst.u[a] = src.u[a];
                        dst.v[a] = src.v[a];
                        const float h = (src.u[a] + src.v[a]) / 3;
                        center[a] = src.p[a] + h;
                        r2[0] += h*h;
                        r2[1] += (src.u[a]-h)*(src.u[a]-h);
                        r2[2] += (src.v[a]-h)*(src.v[a]-h);
                    }
                    dst.radius = std::sqrt((std::max)({ r2[0], r2[1], r2[2] }));
                    const float cx = center[0]-grid[0]-192, cy = center[1]-grid[1]-192, cz = center[2]-z;
                    const size_t group = DxrScene::EmitterCluster(&src,b.triangleCount-j,cx*cx+cy*cy+cz*cz,dst);
                    if (group > 1)
                    {
                        j += group-1;
                        for (int a=0; a<3; ++a) center[a] = dst.p[a]+0.5f*(dst.u[a]+dst.v[a]);
                    }
                    ++count;
                    uint32_t band=0;
                    for (unsigned slab=0;slab<8;++slab)
                        if (std::abs(center[2]-(z-28.f+8.f*slab))<=20.1f+std::abs(dst.radius)) band|=1u<<slab;
                    // Include receivers at the cell corners. The shader checks true 3D range.
                    const float reach = 16 + std::abs(dst.radius) + 5.657f;
                    auto edge = [&](int a, float side) {
                        return int(std::floor((center[a] + side * reach - grid[a] - 64) / 8));
                    };
                    for (int y = (std::max)(0, edge(1,-1)); y <= (std::min)(31, edge(1,1)); ++y)
                        for (int x = (std::max)(0, edge(0,-1)); x <= (std::min)(31, edge(0,1)); ++x)
                        {
                            const float dx = center[0] - grid[0] - 68 - x*8;
                            const float dy = center[1] - grid[1] - 68 - y*8;
                            const float dz = center[2] - z;
                            const float d2 = dx*dx + dy*dy;
                            if (d2 > reach*reach) continue;
                            const int cell = y*32 + x;
                            auto* row = scores[cell];
                            auto* weakest = std::min_element(row, row + 4);
                            const float score = dst.gain * dst.area / (1 + d2 + dz*dz + dst.area);
                            if (score > *weakest)
                            {
                                data.cells[cell][weakest-row] = count;
                                const unsigned shift=8u*unsigned(weakest-row);
                                bands[cell]=(bands[cell]&~(255u<<shift))|(band<<shift);
                                *weakest = score;
                            }
                        }
                }
                if (count == Capacity) break;
            }
            // An empty rebuild after an empty grid leaves every byte intact.
            populated = count != 0;
            if (populated) ++dataVersion;
            valid = true;
        }
    };
}
