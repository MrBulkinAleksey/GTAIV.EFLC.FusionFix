#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

namespace RenderScene
{
    struct ScreenGrid
    {
        enum class Format : uint32_t { R16F = 2, R32F = 4, RGBA16F = 8 };
        uint32_t width = 0, height = 0;
        Format format = Format::RGBA16F;
        constexpr bool operator==(const ScreenGrid&) const = default;
        constexpr uint64_t Bytes() const { return uint64_t(width) * height * uint32_t(format); }
        constexpr ScreenGrid Half() const
        {
            return { (std::max)(1u, width / 2), (std::max)(1u, height / 2), format };
        }
    };

    // Contact shadows and indirect light share the same filtering stages.
    // The full-size output is only needed after a half-size march.
    struct LightingTargets
    {
        enum Slot { Raw, Full, Filter, History0, History1, Count };
        struct Options
        {
            bool half, smoothing, temporal, scalar;
        };
        std::array<ScreenGrid, Count> size{};
        constexpr bool operator==(const LightingTargets&) const = default;
        constexpr bool Required(int slot) const { return slot == Raw; }
        constexpr uint64_t Bytes(Slot slot) const { return size[slot].Bytes(); }

        static constexpr LightingTargets Plan(uint32_t width, uint32_t height, Options use)
        {
            LightingTargets plan;
            if (!width || !height) return plan;
            const ScreenGrid full{ width, height, use.scalar ? ScreenGrid::Format::R16F : ScreenGrid::Format::RGBA16F };
            const auto pass = use.half ? full.Half() : full;
            plan.size[Raw] = pass;
            if (use.half) plan.size[Full] = full;
            if (use.smoothing) plan.size[Filter] = pass;
            if (use.temporal) plan.size[History0] = plan.size[History1] = pass;
            return plan;
        }
    };

    // Private screen-space intermediates, excluding the full-size resolve
    // and scene colour shared with ray tracing and water.
    struct ReflectionTargets
    {
        enum Slot { Trace, HalfResolve, Filter, Fill, Distance, History0, History1, MarchDepth, HalfGuide, Count };
        struct Options
        {
            bool half, guide, halfDepth, smoothing, glass, fallback, neighbours, distanceGate, temporal;
        };

        std::array<ScreenGrid, Count> size{};
        constexpr bool operator==(const ReflectionTargets&) const = default;
        constexpr bool Half() const { return size[HalfResolve].width != 0; }

        static constexpr ReflectionTargets Plan(uint32_t width, uint32_t height, Options use)
        {
            ReflectionTargets plan;
            if (!width || !height) return plan;
            const ScreenGrid full{ width, height };
            const auto half = full.Half();
            const auto pass = use.half ? half : full;
            plan.size[Trace] = pass;
            if (use.half) plan.size[HalfResolve] = half;
            // The raw half-size trace can go directly to the ray tracer.
            else if (use.guide) plan.size[HalfGuide] = half;
            if (use.halfDepth) plan.size[MarchDepth] = { half.width, half.height, ScreenGrid::Format::R32F };
            // Window tracing, fill propagation and smoothing run in sequence.
            if (use.glass || use.neighbours || use.smoothing) plan.size[Filter] = pass;
            if (use.fallback || use.neighbours) plan.size[Fill] = pass;
            if (use.temporal || (use.neighbours && use.distanceGate)) plan.size[Distance] = pass;
            if (use.temporal) plan.size[History0] = plan.size[History1] = pass;
            return plan;
        }

        constexpr bool Required(int slot) const { return slot == Trace || slot == HalfResolve; }
        constexpr uint64_t Bytes(Slot slot) const { return size[slot].Bytes(); }
    };
}
