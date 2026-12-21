#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

namespace RenderScene
{
    // Private screen-space intermediates, excluding the full-size resolve
    // and scene colour shared with ray tracing and water.
    struct ReflectionTargets
    {
        enum Slot { Trace, HalfResolve, Filter, Fill, Distance, History0, History1, MarchDepth, HalfGuide, Count };
        struct Size
        {
            uint32_t width = 0, height = 0;
            constexpr bool operator==(const Size&) const = default;
        };
        struct Options
        {
            bool half, guide, halfDepth, smoothing, glass, fallback, neighbours, distanceGate, temporal;
        };

        std::array<Size, Count> size{};
        constexpr bool operator==(const ReflectionTargets&) const = default;
        constexpr bool Half() const { return size[HalfResolve].width != 0; }

        static constexpr ReflectionTargets Plan(uint32_t width, uint32_t height, Options use)
        {
            ReflectionTargets plan;
            if (!width || !height) return plan;
            const Size half{ (std::max)(1u, width / 2), (std::max)(1u, height / 2) };
            const Size pass = use.half ? half : Size{ width, height };
            plan.size[Trace] = pass;
            if (use.half) plan.size[HalfResolve] = half;
            // The raw half-size trace can go directly to the ray tracer.
            else if (use.guide) plan.size[HalfGuide] = half;
            if (use.halfDepth) plan.size[MarchDepth] = half;
            // Window tracing, fill propagation and smoothing run in sequence.
            if (use.glass || use.neighbours || use.smoothing) plan.size[Filter] = pass;
            if (use.fallback || use.neighbours) plan.size[Fill] = pass;
            if (use.temporal || (use.neighbours && use.distanceGate)) plan.size[Distance] = pass;
            if (use.temporal) plan.size[History0] = plan.size[History1] = pass;
            return plan;
        }

        constexpr uint64_t Bytes(Slot slot) const
        {
            return uint64_t(size[slot].width) * size[slot].height * (slot == MarchDepth ? 4u : 8u);
        }
    };
}
