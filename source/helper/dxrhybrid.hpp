#pragma once

#include "renderer/scene.hpp"
#include "dxrbuildplan.hpp"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <span>

namespace DxrReflections
{
    // One register before the irradiance grid. Zero IDs leave the ray path active.
    struct HybridInfo
    {
        static constexpr uint32_t Maps = 1u, Film = 2u, GI = 4u, Census = 8u;
        uint32_t features = 0, lights[2]{}, refresh = 0;
    };
    static_assert(sizeof(HybridInfo) == 16);

    struct LampShadowCache
    {
        struct Tile
        {
            float position[3]{};
            uint32_t frame = 0, epoch = 0, key = 0;
            bool valid = false;

            bool Matches(const RenderScene::Light& light) const
            {
                return valid && !std::memcmp(position,light.Position,sizeof(position));
            }
        } tiles[2];

        void Prepare(HybridInfo& info, std::span<const RenderScene::Light> lights, const float* eye,
            const float* origin, const uint32_t* geometry, const uint32_t* moving, uint32_t frame, uint32_t epoch,
            std::span<const DxrScene::LampCaster> casters = {}, std::span<const float> demand = {})
        {
            namespace F = RenderScene::LightFlags;
            info.lights[0] = info.lights[1] = info.refresh = 0;
            // Keep moving lights, paired beams and area emitters on ray queries.
            float scores[2]{};
            for (uint32_t i=0;i<lights.size();++i)
            {
                const auto& l = lights[i];
                // A shadowed stationary fill has the same point visibility
                // as a fixture. Unshadowed fills must never consume a tile.
                const bool casts = (l.Flags & F::Fill) ? (l.Flags & F::OccludeFill) != 0 : (l.Flags & F::Lamp) != 0;
                if (!casts || (l.Flags & (F::MovingSource | F::Emergency | F::Cinematic |
                    F::Window | F::FixedSource)) || l.HalfSpacing > 0 ||
                    !(l.InverseRadius >= 1.f/48.f && l.InverseRadius < 1.f)) continue;
                float d2 = 0;
                for (int j=0;j<3;++j)
                {
                    const float d = l.Position[j]-eye[j];
                    d2 += d*d;
                }
                if (!(d2 < 48.f*48.f)) continue;
                const float factor = i<demand.size() ? demand[i] : 1.f;
                const float score = factor*(std::max)({l.Color[0],l.Color[1],l.Color[2]})/(1.f+d2*l.InverseRadius*l.InverseRadius);
                if (score > scores[1])
                {
                    scores[1] = score;
                    info.lights[1] = i+1;
                    if (scores[1] > scores[0])
                    {
                        std::swap(scores[0],scores[1]);
                        std::swap(info.lights[0],info.lights[1]);
                    }
                }
            }
            // Ranking or submission order may change without moving a lamp.
            if ((info.lights[0] && tiles[1].Matches(lights[info.lights[0]-1])) ||
                (info.lights[1] && tiles[0].Matches(lights[info.lights[1]-1])))
                std::swap(info.lights[0],info.lights[1]);

            for (unsigned i=0;i<2;++i)
            {
                auto& tile = tiles[i];
                if (!info.lights[i]) { tile.valid = false; continue; }
                const auto& l = lights[info.lights[i]-1];
                const float radius = 1.f/l.InverseRadius;
                int lo[2],hi[2];
                for (int a=0;a<2;++a)
                {
                    const float pos = l.Position[a]-origin[a];
                    lo[a] = std::clamp(int(std::floor((pos-radius)/24.f)),0,15);
                    hi[a] = std::clamp(int(std::floor((pos+radius)/24.f)),0,15);
                }
                bool movingCaster = false;
                uint32_t key = std::bit_cast<uint32_t>(l.InverseRadius);
                for (int y=lo[1];y<=hi[1];++y)
                    for (int x=lo[0];x<=hi[0];++x)
                    {
                        const int cell = y*16+x;
                        key = (key ^ geometry[cell])*16777619u;
                        if (moving)
                        {
                            movingCaster |= moving[cell] != 0;
                            key = (key ^ moving[cell])*16777619u;
                        }
                    }
                // A missing bound falls back to the full coarse grid. Never
                // mix exact and coarse movement signatures across frames.
                if (!moving)
                {
                    uint32_t local = 0;
                    for (const auto& caster : casters)
                        if (caster.Overlaps(l.Position,radius))
                        {
                            movingCaster = true;
                            local += caster.key;
                        }
                    key = (key ^ local ^ 0xab2364f1u)*16777619u;
                }
                // Keep the short limit around animated geometry. Empty
                // moving-caster cells can retain the six faces longer.
                const uint32_t lifetime = movingCaster ? 4u : 16u;
                if (tile.Matches(l) && tile.epoch == epoch && frame-tile.frame < lifetime && tile.key == key) continue;
                info.refresh |= 1u<<i;
                std::memcpy(tile.position,l.Position,sizeof(tile.position));
                tile.epoch = epoch;
                tile.frame = frame;
                tile.key = key;
                tile.valid = false;
            }
        }

        // Publish only after all six draws have been recorded.
        void Complete(unsigned index) { tiles[index].valid = true; }
    };
}
