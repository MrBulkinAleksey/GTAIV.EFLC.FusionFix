#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <unordered_map>
#include "dxrscene.hpp"

namespace DxrReflections
{
    // Bounded analytic wavefronts in world space. A vehicle contributes once,
    // regardless of the number of meshes, wheels or visible water pixels.
    class Ripples
    {
        struct Source
        {
            float x, y, z;
            uint32_t time;
        };
        struct Impulse
        {
            Source origin;
            float amplitude;
        };
        std::unordered_map<uint32_t, Source> previous;
        std::vector<Impulse> waves;
        uint32_t last = 0;

    public:
        struct Data
        {
            float impulses[32][4]; // xyz world position, signed age (negative for pedestrians)
            float amplitudes[32];
            uint32_t masks[1024];
            uint32_t padding[32];
        } data{};
        static_assert(sizeof(Data) == 4864);

        uint32_t Prepare(const DxrScene::Scene& scene, const float* eye, const float* grid, uint32_t time, bool reset)
        {
            if (reset || time - last > 500u)
            {
                waves.clear();
                previous.clear();
            }
            if (time - last >= 100u || previous.empty())
            {
                last = time;
                std::erase_if(previous, [&](const auto& pair) { return time - pair.second.time > 350u; });
                for (const auto& inst : scene.MovingInstances())
                {
                    namespace I = RayTracingSceneProtocol::InstanceFlags;
                    if (!inst.Owner || !(inst.Flags & (I::Ped | I::Vehicle)) || (inst.Flags & I::VehiclePart)) continue;
                    Source p{inst.Transform[0][3], inst.Transform[1][3], inst.Transform[2][3], time};
                    const float x = p.x - eye[0], y = p.y - eye[1];
                    if (!(x*x + y*y < 96*96 && std::isfinite(p.z))) continue;
                    auto [it, inserted] = previous.try_emplace(inst.Owner, p);
                    if (inserted || it->second.time == time) continue;
                    const Source old = it->second;
                    it->second = p;
                    const float dx = p.x - old.x, dy = p.y - old.y;
                    const float speed = std::sqrt(dx*dx + dy*dy) * 1000.f / float(time - old.time);
                    if (!(speed > 0.3f && speed < 50.f) || std::abs(p.z - old.z) > 2.f) continue;
                    const bool ped = (inst.Flags & I::Ped) != 0;
                    const float strength = ped ? -0.035f * (std::min)(1.f, speed / 2.f) :
                        0.075f * (std::min)(1.f, speed / 6.f);
                    waves.push_back({p, strength});
                }
            }
            std::erase_if(waves, [&](const auto& w) { return time - w.origin.time >= 1400u; });
            // Prefer nearby bodies close to sea level. The shader checks the actual water height.
            auto score = [&](const auto& w) {
                const auto& p = w.origin;
                const float dx = p.x - eye[0], dy = p.y - eye[1];
                return dx*dx + dy*dy + 100*p.z*p.z + float(time - p.time) * 0.25f;
            };
            if (waves.size() > 32)
            {
                std::partial_sort(waves.begin(), waves.begin()+32, waves.end(),
                    [&](const auto& a, const auto& b) { return score(a) < score(b); });
                waves.resize(32);
            }
            std::fill_n(data.masks, 1024, 0u);
            for (uint32_t i = 0; i < waves.size(); ++i)
            {
                const auto& p = waves[i].origin;
                const float age = float(time - p.time + 1u) * 0.001f;
                data.impulses[i][0] = p.x;
                data.impulses[i][1] = p.y;
                data.impulses[i][2] = p.z;
                data.impulses[i][3] = waves[i].amplitude < 0 ? -age : age;
                data.amplitudes[i] = std::abs(waves[i].amplitude);
                const int x = int(std::floor((p.x - grid[0] - 64) / 8));
                const int y = int(std::floor((p.y - grid[1] - 64) / 8));
                for (int v = (std::max)(0,y-1); v <= (std::min)(31,y+1); ++v)
                    for (int u = (std::max)(0,x-1); u <= (std::min)(31,x+1); ++u)
                        data.masks[v*32+u] |= 1u << i;
            }
            return uint32_t(waves.size());
        }
    };
}
