#pragma once

#include "scene.hpp"
#include "half.hpp"
#include <array>
#include <cmath>

namespace RenderScene::EmissionControl
{
    // One-based row in the packet, zero-based channel in each vertex alpha.
    constexpr uint32_t Rows = 64, Channels = 15;
    using Gains = std::array<float,Channels>;
    static_assert(sizeof(Effects::Dimmers) == Rows*(Channels+1)*sizeof(float));

    // Match EmissionUV, including an explicit zero gain on an active draw.
    inline const EmissiveDraw* WindowDraw(const Instance& item, const EmissiveDraw (&draws)[MaxEmissiveDraws])
    {
        const auto row = item.MaterialSlots >> 16;
        if (!row || row > MaxEmissiveDraws || !draws[row-1].Active) return nullptr;
        return &draws[row-1];
    }

    // Applying an affine transform at the three corners gives the same
    // interpolation as transforming each sample. Remove whole wrap periods
    // from the common translation before rounding the corners to half.
    inline void TransformWindowUVs(WindowEmitter& pane, const EmissiveDraw& draw)
    {
        const auto& u = draw.U;
        const auto& v = draw.V;
        const float tx = u[2] - std::round(u[2]), ty = v[2] - std::round(v[2]);
        if (u[0] == 1.f && !u[1] && !tx && !v[0] && v[1] == 1.f && !ty) return;
        const auto transform = [&](uint32_t uv)
        {
            const float x = DecodeHalf(uv), y = DecodeHalf(uv >> 16);
            return PackHalf2(u[0]*x + u[1]*y + tx, v[0]*x + v[1]*y + ty);
        };
        pane.CornerUV = transform(pane.CornerUV);
        pane.AcrossUV = transform(pane.AcrossUV);
        pane.VerticalUV = transform(pane.VerticalUV);
    }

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
