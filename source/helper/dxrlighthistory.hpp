#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include "renderer/scene.hpp"

namespace DxrReflections
{
    // One history per lighting pass, indexed by dispatched frame, not command-list slot.
    // The game can change every index when selecting its 256 highest priority lights.
    class LightHistory
    {
        using Light = RenderScene::Light;
        static constexpr uint32_t Capacity = RenderScene::MaxLights;
        static_assert(Capacity == 256); // reservoir index is eight bits
        Light previous[Capacity]{};
        uint32_t previousCount = 0;
        uint16_t serial = 0;

        struct Match
        {
            uint32_t index = Capacity;
            float best = 1e9f, second = 1e9f;

            void Consider(uint32_t candidate, float d2)
            {
                if (d2 < best)
                {
                    second = best;
                    best = d2;
                    index = candidate;
                }
                else if (d2 < second)
                    second = d2;
            }

            bool Unique() const { return index != Capacity && second > best * 1.5f + 0.0001f; }
        };

        static bool Eligible(const Light& l)
        {
            namespace F = RenderScene::LightFlags;
            return !(l.Flags & (F::Emergency | F::Fill));
        }

        static bool Compatible(const Light& a, const Light& b)
        {
            namespace F = RenderScene::LightFlags;
            if ((a.Flags & F::Cinematic) && a.Pad[0] != b.Pad[0]) return false;
            // Fog weights are re-evaluated at the current sample. A shaft
            // fading with distance does not change the identity of the lamp.
            if (((a.Flags ^ b.Flags) & ~F::VolumeMask) || a.InverseRadius != b.InverseRadius ||
                a.OuterCos != b.OuterCos || a.InnerCos != b.InnerCos || a.HalfSpacing != b.HalfSpacing)
                return false;
            if (a.Flags & F::Spot)
            {
                const float alignment = a.Direction[0]*b.Direction[0] + a.Direction[1]*b.Direction[1] + a.Direction[2]*b.Direction[2];
                if (alignment < 0.985f) return false;
            }
            // Permit gradual brightness changes. Reject switching colour or a sharp intensity cut.
            const float p = (std::max)({a.Color[0], a.Color[1], a.Color[2]});
            const float q = (std::max)({b.Color[0], b.Color[1], b.Color[2]});
            if (p <= 0.f || q < 0.5f*p || q > 2.f*p) return false;
            for (int k = 0; k < 3; ++k)
                if (std::abs(a.Color[k]*q - b.Color[k]*p) > 0.08f*p*q) return false;
            return true;
        }

    public:
        void Reset() { previousCount = 0; }

        // Two one-based current indices per word. Zero means the previous sample expired.
        // Pad[1] is private to the helper's copy. All 16-bit identities,
        // including zero on wrap, are valid. Only the mapping expires a slot.
        void Prepare(Light (&lights)[Capacity], uint32_t count, uint32_t (&mapping)[Capacity / 2])
        {
            namespace F = RenderScene::LightFlags;
            std::fill_n(mapping, Capacity / 2, 0u);
            Match current[Capacity], old[Capacity];
            uint32_t order[Capacity], size = 0;
            for (uint32_t j = 0; j < previousCount; ++j)
                if (Eligible(previous[j])) order[size++] = j;
            std::sort(order, order + size, [&](uint32_t a, uint32_t b) {
                return previous[a].Position[0] < previous[b].Position[0];
            });
            for (uint32_t i = 0; i < count; ++i)
            {
                const auto& l = lights[i];
                if (!Eligible(l)) continue;
                // A verified beam can move several metres between frames. The distance
                // bound still rejects teleports. Unkeyed vehicles only match each other.
                const bool vehicle = (l.Flags & F::MovingSource) != 0;
                const float radius = vehicle ? (l.Pad[0] != 0.f ? 6.f : 1.f) : ((l.Flags & F::Cinematic) ? 1.5f : 0.01f);
                const auto first = std::lower_bound(order, order + size, l.Position[0] - radius,
                    [&](uint32_t j, float x) { return previous[j].Position[0] < x; });
                for (auto it = first; it != order + size; ++it)
                {
                    const uint32_t j = *it;
                    const auto& p = previous[j];
                    const float x = p.Position[0] - l.Position[0];
                    if (x > radius) break;
                    if (vehicle && l.Pad[0] != p.Pad[0]) continue;
                    const float y = p.Position[1] - l.Position[1], z = p.Position[2] - l.Position[2];
                    const float d2 = x*x + y*y + z*z;
                    if (d2 > radius*radius || !Compatible(l, p)) continue;
                    current[i].Consider(j, d2);
                    old[j].Consider(i, d2);
                }
            }
            for (uint32_t i = 0; i < count; ++i)
            {
                if (!Eligible(lights[i])) continue;
                const auto j = current[i].index;
                if (current[i].Unique() && old[j].Unique() && old[j].index == i)
                {
                    mapping[j / 2] |= (i + 1u) << (16u * (j & 1u));
                    lights[i].Pad[1] = previous[j].Pad[1];
                }
                else
                    lights[i].Pad[1] = float(++serial);
            }
            std::copy_n(lights, count, previous);
            previousCount = count;
        }
    };
}
