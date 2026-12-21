#pragma once

#include "scene.hpp"
#include "sprites.hpp"
#include <array>
#include <cmath>

namespace RenderScene
{
    // A successful resolve can contain only GI or local lights even when
    // the host requested sun shadows. A stationary sunlit frame is still
    // a valid source of lighting history when the camera starts moving.
    struct SunShadowInput
    {
        bool present = false, moving = false, continuous = false;

        static SunShadowInput From(const FrameData& frame, uint32_t activeEffects, bool partialMotion)
        {
            if (!(frame.Flags & activeEffects & ReflectionFlags::SunShadows) ||
                !(frame.SunIntensity > 0.f) || frame.Fx.Debug) return {};
            // Camera-only velocity cannot distinguish a moving object from a
            // static receiver. Pure pans have no translation to track.
            const auto& m = frame.RelativeWorldToPreviousClip;
            const float shift = std::abs(m[0][3]) + std::abs(m[1][3]) + std::abs(m[3][3]);
            return {true, !partialMotion && std::isfinite(shift) && shift > 0.005f,
                (frame.Flags & activeEffects & ReflectionFlags::HistoryValid) != 0};
        }

        bool CanReuse(bool previousSun) const { return previousSun && moving && continuous; }
    };

    inline bool CanTrackSunShadow(const FrameData& frame, bool partialMotion)
    {
        return SunShadowInput::From(frame,frame.Flags,partialMotion).moving;
    }

    // Convert (unjittered pixel XY, depth, 1) to the previous homogeneous
    // pixel XYW, keeping both images in current render pixels. W is the
    // ratio of previous to current view depth for a static receiver.
    struct LightingDepthProjection
    {
        float inverseRange = 0.f;
        float inverseFar = 0.f;
        float previous[3][4]{};

        enum class DepthAxis { OneMinusZ, InverseViewDepth };

        static LightingDepthProjection From(const FrameData& frame, uint32_t width, uint32_t height,
            DepthAxis depth = DepthAxis::OneMinusZ)
        {
            if (!width || !height || !(frame.NearClip > 0.f && frame.FarClip > frame.NearClip)) return {};
            const double farInv = 1.0 / frame.FarClip;
            const double range = 1.0 / frame.NearClip - farInv;
            LightingDepthProjection result{float(range),float(farInv)};
            double clip[3][4]{};
            for (int axis = 0; axis < 3; ++axis)
            {
                const auto& row = frame.RelativeWorldToPreviousClip[axis == 2 ? 3 : axis];
                for (int i = 0; i < 4; ++i)
                    for (int j = 0; j < 3; ++j)
                        clip[axis][i] += double(row[j]) * frame.ClipToRelativeWorld[j][i];
                auto& v = clip[axis];
                // Evaluate homogeneous W from the clip distances. Subtracting
                // the inverse matrix's large Z terms loses far-plane detail.
                if (depth == DepthAxis::InverseViewDepth)
                {
                    // z = 1 + farInv/range - inverseViewDepth/range.
                    // Keep the eye translation entirely in the depth column.
                    const double slope = v[2] / range;
                    v[3] += v[2] - v[0] + v[1] + slope * farInv;
                    v[2] = row[3] - slope;
                }
                else
                {
                    v[3] += v[2] - v[0] + v[1] + row[3] * farInv;
                    v[2] = row[3] * range - v[2];
                }
                v[0] *= 2.0 / width;
                v[1] *= -2.0 / height;
            }
            for (int i = 0; i < 4; ++i)
            {
                result.previous[0][i] = float((clip[2][i] + clip[0][i]) * (0.5 * width));
                result.previous[1][i] = float((clip[2][i] - clip[1][i]) * (0.5 * height));
                result.previous[2][i] = float(clip[2][i]);
            }
            return result;
        }
    };

    // All changes are relative to the authored camera and light rig.
    struct ViewAdjustments
    {
        float right = 0, forward = 0, up = 0, yaw = 0, pitch = 0;
        float sun = 1, azimuth = 0, ambient = 1, local = 1, fog = 1;

        bool Valid() const
        {
            auto gain = [](float x) { return x >= 0 && x <= 16; };
            return std::abs(right) <= 100 && std::abs(forward) <= 100 && std::abs(up) <= 100 &&
                std::abs(yaw) <= 180 && std::abs(pitch) <= 90 && std::abs(azimuth) <= 180 &&
                gain(sun) && gain(ambient) && gain(local) && gain(fog);
        }
    };

    class ViewSequence
    {
        using Vec = std::array<double,3>;
        struct Projection
        {
            Vec rows[4]{};
            double offsets[4]{};
            Vec eye{};
        } previous;
        bool havePrevious = false;
        static constexpr double Degrees = 0.017453292519943295;

        static double Dot(const Vec& a, const Vec& b)
        {
            return a[0]*b[0]+a[1]*b[1]+a[2]*b[2];
        }

        static bool Normalize(Vec& v)
        {
            const double n = std::sqrt(Dot(v,v));
            if (!(n > 1e-10) || !std::isfinite(n)) return false;
            for (auto& x : v) x /= n;
            return true;
        }

        // Rotate a vector in an orthonormal plane, preserving camera handedness.
        static Vec Rotate(Vec v, const Vec& a, const Vec& b, double angle)
        {
            const auto x = Dot(v,a), y = Dot(v,b);
            const auto c = std::cos(angle), s = std::sin(angle);
            for (int i=0; i<3; ++i)
                v[i] += (x*(c-1)-y*s)*a[i] + (x*s+y*(c-1))*b[i];
            return v;
        }

        bool Move(FrameData& f, const ViewAdjustments& view)
        {
            auto& inv = f.ClipToRelativeWorld;
            auto& vp = f.WorldToClip;
            Vec right{inv[0][0],inv[1][0],inv[2][0]};
            Vec up{inv[0][1],inv[1][1],inv[2][1]};
            Vec forward{vp[3][0],vp[3][1],vp[3][2]};
            if (!Normalize(forward) || !Normalize(right) || !Normalize(up) ||
                std::abs(Dot(right,up)) > 0.001 || std::abs(Dot(forward,right)) > 0.001 ||
                std::abs(Dot(forward,up)) > 0.001) return false;
            const auto turned = Rotate(forward,forward,right,view.yaw*Degrees);
            auto rotate = [&](Vec v)
            {
                return Rotate(Rotate(v,forward,right,view.yaw*Degrees),turned,up,view.pitch*Degrees);
            };
            Vec eye{f.EyePosition[0],f.EyePosition[1],f.EyePosition[2]};
            Projection current;
            for (int i=0; i<3; ++i)
            {
                f.EyePosition[i] = float(eye[i]+view.right*right[i]+view.forward*forward[i]+view.up*up[i]);
                current.eye[i] = f.EyePosition[i];
            }
            // VP maps absolute positions. Its inverse here is translation-free.
            // Rotate VP rows and inverse columns by the same world rotation.
            for (int i=0; i<4; ++i)
            {
                Vec row{vp[i][0],vp[i][1],vp[i][2]};
                current.offsets[i] = vp[i][3]+Dot(row,eye);
                current.rows[i] = rotate(row);
                const auto column = rotate({inv[0][i],inv[1][i],inv[2][i]});
                for (int j=0; j<3; ++j)
                {
                    vp[i][j] = float(current.rows[i][j]);
                    inv[j][i] = float(column[j]);
                }
                vp[i][3] = float(current.offsets[i]-Dot(current.rows[i],current.eye));
            }
            const auto& old = havePrevious && (f.Flags & ReflectionFlags::HistoryValid) ? previous : current;
            Vec delta{};
            for (int i=0; i<3; ++i) delta[i] = current.eye[i]-old.eye[i];
            for (int i=0; i<4; ++i)
            {
                for (int j=0; j<3; ++j) f.RelativeWorldToPreviousClip[i][j] = float(old.rows[i][j]);
                f.RelativeWorldToPreviousClip[i][3] = float(old.offsets[i]+Dot(old.rows[i],delta));
            }
            previous = current;
            havePrevious = true;
            return true;
        }

    public:
        // Author a camera from scratch in a Z-up world. The base camera looks
        // along +Y. Set HistoryValid before calling this for consecutive frames.
        bool Perspective(FrameData& f, float verticalDegrees, float aspect, float nearZ, float farZ,
                         float x, float y, float z, float yaw, float pitch)
        {
            ViewAdjustments orientation{};
            orientation.yaw = yaw;
            orientation.pitch = pitch;
            if (!(verticalDegrees > 0 && verticalDegrees < 180 && aspect > 0 && nearZ > 0 && farZ > nearZ) ||
                !std::isfinite(aspect) || !std::isfinite(farZ) || !orientation.Valid() ||
                !std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) return false;
            const float sy = float(1.0/std::tan(verticalDegrees*Degrees*0.5));
            const float sx = sy/aspect;
            const float a = farZ/(farZ-nearZ), b = -nearZ*a;
            if (!(sx > 0 && b < 0) || !std::isfinite(sx) || !std::isfinite(sy) ||
                !std::isfinite(b) || !std::isfinite(1.f/b) || !std::isfinite(1.f/sx)) return false;
            f.NearClip = nearZ;
            f.FarClip = farZ;
            f.EyePosition[0] = x;
            f.EyePosition[1] = y;
            f.EyePosition[2] = z;
            auto& vp = f.WorldToClip;
            auto& inv = f.ClipToRelativeWorld;
            for (auto& row : vp) for (auto& v : row) v = 0;
            for (auto& row : inv) for (auto& v : row) v = 0;
            vp[0][0] = sx; vp[0][3] = -sx*x;
            vp[1][2] = sy; vp[1][3] = -sy*z;
            vp[2][1] = a;  vp[2][3] = b-a*y;
            vp[3][1] = 1;  vp[3][3] = -y;
            inv[0][0] = 1.f/sx;
            inv[1][3] = 1;
            inv[2][1] = 1.f/sy;
            inv[3][2] = 1.f/b; inv[3][3] = -a/b;
            return Move(f,orientation) && (!f.Fx.Distant || ReflectionSprites::Reindex(f));
        }

        // Call once per decoded frame, before building the acceleration structures.
        bool Apply(FrameData& f, const ViewAdjustments& view)
        {
            if (!view.Valid() || f.LightCount > MaxLights) return false;
            if (view.right || view.forward || view.up || view.yaw || view.pitch)
            {
                if (!Move(f,view)) return false;
                if (f.Fx.Distant && (view.right || view.forward || view.up) && !ReflectionSprites::Reindex(f))
                    return false;
            }
            else havePrevious = false;
            if (view.azimuth)
            {
                const double angle = view.azimuth*Degrees;
                const auto x = f.SunDirection[0], y = f.SunDirection[1];
                f.SunDirection[0] = float(x*std::cos(angle)-y*std::sin(angle));
                f.SunDirection[1] = float(x*std::sin(angle)+y*std::cos(angle));
            }
            f.SunIntensity *= view.sun;
            f.AmbientScale *= view.ambient;
            for (auto& v : f.Fx.Paint.Ambient) v *= view.ambient;
            for (auto& v : f.Fx.Paint.Hemisphere) v *= view.ambient;
            for (uint32_t i=0; i<f.LightCount; ++i)
                for (auto& channel : f.Lights[i].Color) channel *= view.local;
            f.FogDensity *= view.fog;
            f.FogLightDensity *= view.fog;
            if (!view.fog) f.Flags &= ~ReflectionFlags::Fog;
            return true;
        }
    };
}
