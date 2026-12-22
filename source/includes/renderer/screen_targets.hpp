#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>

namespace RenderScene
{
    // Keep host scratch through short handoffs and alternating fallback
    // frames. Only a continuous stretch of confirmed helper frames can
    // retire it. A busy guide can defer the release beyond that point.
    struct ScreenTargetRetirement
    {
        static constexpr uint32_t RetireFrames = 600;
        uint32_t last = 0, consecutive = 0;

        constexpr bool Observe(uint32_t frame)
        {
            if (!frame)
            {
                *this = {};
                return false;
            }
            if (frame != last)
            {
                if (frame != last + 1u) consecutive = 0;
                if (consecutive < RetireFrames) ++consecutive;
                last = frame;
            }
            return consecutive == RetireFrames;
        }
    };

    struct ScreenGrid
    {
        enum class Format : uint32_t { L8 = 1, R16F = 2, R32F = 4, RGBA16F = 8 };
        uint32_t width = 0, height = 0;
        Format format = Format::RGBA16F;
        uint32_t levels = 1;
        constexpr bool operator==(const ScreenGrid&) const = default;
        constexpr uint64_t Bytes() const
        {
            if (!width || !height) return 0;
            uint64_t pixels = 0;
            auto grid = *this;
            for (uint32_t i = 0; i < levels; ++i)
            {
                pixels += uint64_t(grid.width) * grid.height;
                grid = grid.Half();
            }
            return pixels * uint32_t(format);
        }
        constexpr ScreenGrid Half() const
        {
            return { (std::max)(1u, width / 2), (std::max)(1u, height / 2), format };
        }
    };

    struct OcclusionTargets
    {
        enum Slot { Depth, Raw, Filter, History0, History1, Count };
        struct Options
        {
            bool half, gtao, blur, temporal, wide;
            int maxLevels, logMaxOffset, steps;
        };
        std::array<ScreenGrid, Count> size{};
        constexpr bool operator==(const OcclusionTargets&) const = default;
        constexpr bool Required(int slot) const { return slot == Depth || slot == Raw; }
        constexpr uint64_t Bytes(Slot slot) const { return size[slot].Bytes(); }

        static constexpr OcclusionTargets Plan(uint32_t width, uint32_t height, Options use)
        {
            OcclusionTargets plan;
            if (!width || !height) return plan;
            const ScreenGrid full{ width, height, use.wide ? ScreenGrid::Format::R16F : ScreenGrid::Format::L8 };
            const auto pass = use.half ? full.Half() : full;
            int levels = (std::min)(use.maxLevels, int(std::bit_width((std::max)(width, height))));
            if (use.gtao)
            {
                // Match ComputeGTAO and DepthMip in AO.fx. Each offset is
                // bounded by the larger of step+1 and a quarter screen height.
                const auto radius = (std::max)(uint32_t(use.steps), pass.height / 4);
                levels = (std::min)(levels, int(std::bit_width(radius)) - use.logMaxOffset);
            }
            plan.size[Depth] = { width, height, ScreenGrid::Format::R32F, uint32_t((std::max)(1, levels)) };
            plan.size[Raw] = pass;
            if (use.blur) plan.size[Filter] = pass;
            // Small temporal updates would stall at an 8-bit quantization step.
            if (use.gtao && use.temporal)
                plan.size[History0] = plan.size[History1] = { pass.width, pass.height, ScreenGrid::Format::R16F };
            return plan;
        }
    };

    // The scene copied before fog contains the previous bounce at the
    // gain used to draw it. A live settings change can leave its grid intact.
    struct IndirectLightSettings
    {
        float intensity{}, maxBrightness{}, occlusion{}, rayLength{}, thickness{}, maxDistance{};
        constexpr bool operator==(const IndirectLightSettings&) const = default;

        constexpr float ExcessFraction() const
        {
            return intensity > 1.f ? 1.f - 1.f / intensity : 0.f;
        }
    };

    // Contact shadows and indirect light share the same filtering stages.
    // The full-size output is only needed after a half-size march.
    struct LightingTargets
    {
        enum Slot { Raw, Full, Filter, History0, History1, Count };
        // Local to one lighting phase. Advance only after both MRT outputs
        // have been written. Each effect owns its own history index.
        struct Pending
        {
            enum Stage { Separate, Marched, Filtered, Accumulated };
            Stage stage = Separate;
            bool contactHistory = false;

            constexpr explicit operator bool() const { return stage != Separate; }
            constexpr int Source(int historyIndex) const
            {
                if (stage == Accumulated) return History0 + historyIndex;
                return stage == Filtered ? Filter : Raw;
            }
        };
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
            bool scalarDistance = false;
        };

        std::array<ScreenGrid, Count> size{};
        constexpr bool operator==(const ReflectionTargets&) const = default;
        constexpr bool Half() const { return size[HalfResolve].width != 0; }
        constexpr Slot GuideSlot() const { return Half() ? Trace : HalfGuide; }

        // Test the allocation currently in use. Changing to a different
        // slot of identical dimensions can still release the old texture.
        constexpr bool ReplacesGuide(const ReflectionTargets& next) const
        {
            const auto slot = GuideSlot();
            return size[slot].width && size[slot] != next.size[slot];
        }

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
            if (use.temporal || (use.neighbours && use.distanceGate))
                plan.size[Distance] = { pass.width, pass.height, use.scalarDistance ? ScreenGrid::Format::R16F : pass.format };
            if (use.temporal) plan.size[History0] = plan.size[History1] = pass;
            return plan;
        }

        constexpr bool Required(int slot) const { return slot == Trace || slot == HalfResolve; }
        constexpr uint64_t Bytes(Slot slot) const { return size[slot].Bytes(); }
    };
}
