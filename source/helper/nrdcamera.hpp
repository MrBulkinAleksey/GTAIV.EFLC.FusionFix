#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include "renderer/scene.hpp"

namespace RenderScene
{
    // NRD consumes column-major matrices, unjittered UV velocities and
    // jitter in *sample* pixels. The host gives the raster offset instead.
    struct NrdCamera
    {
        float view[16]{}, projection[16]{}, jitter[2]{};

        float uvScale[2]{}, uvBias[2]{};

        bool Read(const FrameData& f, uint32_t width, uint32_t height)
        {
            if (!width || !height) return false;
            const auto& vp = f.WorldToClip;
            const auto& inv = f.ClipToRelativeWorld;
            for (int axis = 0; axis < 3; ++axis)
            {
                float len2 = 0;
                for (int k = 0; k < 3; ++k)
                {
                    float v = axis == 2 ? vp[3][k] : inv[k][axis];
                    view[k * 4 + axis] = v;
                    len2 += v * v;
                }
                if (!std::isfinite(len2) || len2 < 1e-10f) return false;
                const float length = std::sqrt(len2);
                view[12 + axis] = 0;
                for (int k = 0; k < 3; ++k)
                {
                    float& v = view[k * 4 + axis];
                    v /= length;
                    view[12 + axis] -= v * f.EyePosition[k];
                }
                if (!std::isfinite(view[12 + axis])) return false;
            }
            view[15] = 1;
            // Keep lens offsets and the original depth convention, including
            // reversed depth. The inverse projection's last row gives 1/B.
            if (!(std::abs(inv[3][2]) > 1e-9f)) return false;
            projection[14] = 1.f / inv[3][2];
            projection[11] = 1;
            for (int axis = 0; axis < 3; ++axis)
            {
                projection[8 + axis] = 0;
                for (int k = 0; k < 3; ++k)
                    projection[8 + axis] += vp[axis][k] * view[k * 4 + 2];
            }
            for (int axis = 0; axis < 2; ++axis)
            {
                projection[5 * axis] = 0;
                for (int k = 0; k < 3; ++k)
                    projection[5 * axis] += vp[axis][k] * view[k * 4 + axis];
                if (!(projection[5 * axis] > 0) || !std::isfinite(f.Jitter[axis])) return false;
                const float phase = float((f.FrameIndex >> axis) & 1u);
                // Each cell samples pixel 2*i+phase. Account for an odd
                // extent and fold any excess raster offset (e.g. D3D9
                // half-texel correction) into the lens and velocity bias.
                const float offset = phase - 0.5f - f.Jitter[axis];
                jitter[axis] = std::clamp(offset * 0.5f,-0.5f,0.5f);
                const uint32_t extent = axis ? height : width;
                const float padded = float(extent + (extent & 1u));
                uvScale[axis] = float(extent) / padded;
                uvBias[axis] = (2.f * jitter[axis] - offset) / padded;
                projection[5 * axis] *= uvScale[axis];
                projection[8 + axis] = projection[8 + axis] * uvScale[axis] +
                    (axis ? -1.f : 1.f) * (uvScale[axis] - 1.f + 2.f * uvBias[axis]);
            }
            for (float v : projection) if (!std::isfinite(v)) return false;
            return true;
        }
    };
}
