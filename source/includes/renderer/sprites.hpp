#pragma once

#include "scene.hpp"
#include <cmath>
#include <cstring>

namespace RenderScene::ReflectionSprites
{
    constexpr auto MaxLocal = std::extent_v<decltype(Effects::Particle)>;
    constexpr auto MaxDistant = std::extent_v<decltype(Effects::Far)>;
    static_assert(MaxLocal == 64 && MaxDistant == 128);
    static_assert(sizeof(Effects::Sectors) == 64*4*sizeof(uint32_t));

    inline void Clear(FrameData& frame)
    {
        auto& fx = frame.Fx;
        fx.Particles = fx.Distant = 0;
        std::memset(frame.SecondaryDistant,0,sizeof(frame.SecondaryDistant));
        std::memset(fx.Sectors,0,sizeof(fx.Sectors));
    }

    inline bool Valid(const Sprite& sprite)
    {
        if (!(sprite.Radius > 0.f) || !std::isfinite(sprite.Radius) || !std::isfinite(sprite.Opacity)) return false;
        for (auto v : sprite.Position) if (!std::isfinite(v)) return false;
        for (auto v : sprite.Color) if (!std::isfinite(v)) return false;
        return true;
    }

    // A sprite carries additive colour and a scalar transmission. A
    // multiplicative draw needs its RGB texture and destination colour.
    // Keep those draws and mesh faces in the full billboard list only.
    constexpr bool CanReflectBillboard(uint32_t flags)
    {
        namespace B = BillboardFlags;
        return !(flags & (B::Triangle | B::Multiply | B::MeshFace | B::MeshInstance));
    }

    // Use a radial glow, a camera-facing ellipse or a pulled-forward flash.
    inline bool Add(FrameData& frame, const Sprite& sprite, float halfWidth = 0.f,
        float halfHeight = 0.f, float pull = 0.f)
    {
        auto& fx = frame.Fx;
        if (fx.Particles >= MaxLocal || !Valid(sprite) || !std::isfinite(halfWidth) ||
            !std::isfinite(halfHeight) || !std::isfinite(pull) || halfWidth < 0.f || halfHeight < 0.f ||
            pull < 0.f || ((halfWidth > 0.f) != (halfHeight > 0.f)) ||
            (pull > 0.f && (halfWidth > 0.f || sprite.Opacity < 0.f))) return false;
        auto& shape = fx.ParticleShape[fx.Particles];
        shape[0] = halfWidth;
        shape[1] = halfHeight;
        shape[2] = pull;
        shape[3] = 0.f;
        fx.Particle[fx.Particles++] = sprite;
        return true;
    }

    namespace Detail
    {
        inline void Index(FrameData& frame, uint32_t id)
        {
            auto& fx = frame.Fx;
            const auto& s = fx.Far[id];
            const double x = double(s.Position[0])-frame.EyePosition[0];
            const double y = double(s.Position[1])-frame.EyePosition[1];
            const double distance = std::sqrt(x*x+y*y);
            // GatherSprites admits ray origins within 25 m in XY. Enlarge
            // the disc by that displacement and the shader's minimum radius.
            const double reach = 25.0 + (s.Radius > 0.032f ? s.Radius : 0.032f);
            int first = 0, last = 63;
            if (distance > reach)
            {
                constexpr double scale = 32.0/3.14159265358979323846;
                const double centre = std::atan2(y,x)*scale;
                const double width = std::asin(reach/distance)*scale+0.001;
                first = int(std::floor(centre-width));
                last = int(std::floor(centre+width));
            }
            for (int j=first; j<=last; ++j)
                fx.Sectors[uint32_t(j)&63u][id/32] |= 1u << (id&31);
        }
    }

    inline bool AddDistant(FrameData& frame, const Sprite& sprite, bool secondaryOnly = false)
    {
        auto& fx = frame.Fx;
        if (fx.Distant >= MaxDistant || !Valid(sprite) || !std::isfinite(frame.EyePosition[0]) ||
            !std::isfinite(frame.EyePosition[1])) return false;
        fx.Far[fx.Distant] = sprite;
        const uint32_t bit = 1u << (fx.Distant & 31u);
        auto& mask = frame.SecondaryDistant[fx.Distant >> 5u];
        if (secondaryOnly) mask |= bit;
        else mask &= ~bit;
        Detail::Index(frame,fx.Distant);
        ++fx.Distant;
        return true;
    }

    // Rebuild after translating the eye while retaining world-space sprites.
    inline bool Reindex(FrameData& frame)
    {
        auto& fx = frame.Fx;
        if (fx.Distant > MaxDistant || !std::isfinite(frame.EyePosition[0]) ||
            !std::isfinite(frame.EyePosition[1])) return false;
        for (uint32_t i=0; i<fx.Distant; ++i) if (!Valid(fx.Far[i])) return false;
        std::memset(fx.Sectors,0,sizeof(fx.Sectors));
        for (uint32_t i=0; i<fx.Distant; ++i) Detail::Index(frame,i);
        return true;
    }
}
