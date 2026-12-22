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
        bool valid{};
        uint32_t lastTriangle{};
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

        uint64_t DataVersion() const { return dataVersion; }
        // Every nonzero cell entry is a one-based index. Keep the full
        // per-frame stride but copy only through the last referenced row.
        size_t TriangleBytes() const { return lastTriangle * sizeof(Triangle); }

        void Clear()
        {
            if (lastTriangle)
            {
                std::memset(data.cells, 0, sizeof(data.cells));
                lastTriangle = 0;
                ++dataVersion;
            }
            valid = false;
        }

        template<class Gain>
        void Prepare(const DxrScene::Scene& scene, const float* grid, float eyeZ, Gain gain)
        {
            const auto& signs = scene.Signs();
            const auto& geometry = scene.EmitterTriangles();
            const float z = std::floor(eyeZ / 16.0f) * 16.0f + 8.0f;
            bool dirty = !valid || revision != scene.EmitterRevision() ||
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
            uint32_t visited = 0;
            for (const auto& entry : ranked)
            {
                const auto& b = signs[entry.second];
                for (size_t j = 0; j < b.triangleCount && visited < Capacity; ++j)
                {
                    const auto& src = geometry[b.firstTriangle + j];
                    // Bound CPU work even if every proposal misses the grid.
                    // Only advance the upload when a cell takes this row.
                    ++visited;
                    const uint32_t candidate = lastTriangle + 1u;
                    auto& dst = triangles[lastTriangle];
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
                    const float dz = center[2] - z;
                    VisitEmitterCells<32,8>(center,grid,dst.radius,[&](int cell, float d2) {
                        auto* row = scores[cell];
                        auto* weakest = std::min_element(row, row + 4);
                        const float score = dst.gain * dst.area / (1 + d2 + dz*dz + dst.area);
                        if (score > *weakest)
                        {
                            data.cells[cell][weakest-row] = candidate;
                            lastTriangle = candidate;
                            *weakest = score;
                        }
                    });
                }
                if (visited == Capacity) break;
            }
            // An empty rebuild after an empty grid leaves every byte intact.
            if (lastTriangle) ++dataVersion;
            valid = true;
        }
    };
}
