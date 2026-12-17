#pragma once

#include "scene.hpp"
#include <array>
#include <cmath>

namespace RenderScene::EmissionControl
{
    // One-based row in the packet, zero-based channel in each vertex alpha.
    constexpr uint32_t Rows = 64, Channels = 15;
    using Gains = std::array<float,Channels>;
    static_assert(sizeof(Effects::Dimmers) == Rows*(Channels+1)*sizeof(float));

    inline uint32_t Row(const Instance& instance)
    {
        const auto row = instance.Flags >> 24;
        return (instance.Flags & MaterialTraits::ControlledEmitter) && row <= Rows ? row : 0;
    }

    inline bool Bind(Instance& instance, uint32_t row)
    {
        if (!row || row > Rows || !(instance.Flags & MaterialTraits::Emissive)) return false;
        instance.Flags = (instance.Flags & 0x00ffffffu) | MaterialTraits::ControlledEmitter | (row << 24);
        return true;
    }

    inline bool Set(FrameData& frame, uint32_t row, const Gains& gains, float fallback = 1.f)
    {
        if (!row || row > Rows || !std::isfinite(fallback) || fallback < 0.f) return false;
        for (auto v : gains) if (!std::isfinite(v) || v < 0.f) return false;
        auto& dst = frame.Fx.Dimmers[row-1];
        for (unsigned i=0; i<Channels; ++i) dst[i] = gains[i];
        dst[Channels] = fallback;
        return true;
    }
}
