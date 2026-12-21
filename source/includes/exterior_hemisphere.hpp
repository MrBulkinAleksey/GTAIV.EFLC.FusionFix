#pragma once

#include <cmath>

namespace GtaIV
{
    // REFLECTION_MAP_COLOUR uses a displaced eye and stereographic UVs.
    // Share the same origin and axes between the cloud draw and the DXR capture.
    struct ExteriorHemisphere
    {
        float origin[3]{}, basis[4]{};

        // An odd integer reduction maps every destination centre to
        // a source centre. Otherwise colour spans multiple depth texels.
        static constexpr float DepthFootprintSide(unsigned source, unsigned target)
        {
            return target && source % target == 0 && (source / target) % 2 == 1 ? 0.f : float(source);
        }

        bool Read(const float (&view)[4][4])
        {
            for (const auto& row : view)
                for (float v : row)
                    if (!std::isfinite(v)) return false;
            if (std::abs(view[2][2] + 1.f) > 0.001f || std::abs(view[0][2]) > 0.001f ||
                std::abs(view[1][2]) > 0.001f ||
                std::abs(view[2][0]) > 0.001f || std::abs(view[2][1]) > 0.001f ||
                std::abs(view[0][0]*view[0][0] + view[0][1]*view[0][1] - 1.f) > 0.002f ||
                std::abs(view[1][0]*view[1][0] + view[1][1]*view[1][1] - 1.f) > 0.002f ||
                std::abs(view[0][0]*view[1][0] + view[0][1]*view[1][1]) > 0.002f) return false;

            for (int i = 0; i < 3; ++i) origin[i] = view[3][i] - 512.f * view[2][i];
            for (int i = 0; i < 2; ++i)
            {
                basis[i] = view[0][i];
                basis[2+i] = -view[1][i]; // D3D texture V grows down.
            }
            return true;
        }

        // Invert the orthonormal basis used by EnvironmentSky. Rotating
        // the quad UVs leaves the inverse stereographic lift to RayClouds_PS.
        void WorldUV(float& u, float& v) const
        {
            const float x = u - 0.5f, y = v - 0.5f;
            u = 0.5f + basis[0]*x + basis[2]*y;
            v = 0.5f + basis[1]*x + basis[3]*y;
        }
    };
}
