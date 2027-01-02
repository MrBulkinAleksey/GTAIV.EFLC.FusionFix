#pragma once

#include <cmath>

namespace GtaIV
{
    // A cold hemisphere is seeded at lower resolution. Subsequent frames
    // refresh one full-detail tile. Reuse the scene march targets in both cases.
    struct RayCloudUpdate
    {
        unsigned x{}, y{}, extent{}, width{}, height{};
        bool Upscale() const { return width < extent || height < extent; }

        // An undersampled tile needs its first and last rays on the shared
        // edges. Expand the march rectangle by half a sample at each end,
        // then inset the lighting quad to recover the original directions.
        struct Axis
        {
            float origin{}, span{}, inset{};
            float LightUV(float uv) const { return inset + uv * (1.f - 2.f * inset); }
        };

        Axis MapAxis(unsigned offset, unsigned samples, unsigned size) const
        {
            if (!size) return {};
            const float scale = 1.f / float(size);
            const float length = float(extent) * scale;
            if (extent == size || samples >= extent || samples < 2)
                return {float(offset) * scale, length, 0.f};
            const float step = length / float(samples - 1);
            return {float(offset) * scale - 0.5f * step, length + step, 0.5f / float(samples)};
        }

        static RayCloudUpdate Plan(unsigned size, unsigned tile, unsigned frame, bool continuous,
            unsigned availableWidth, unsigned availableHeight)
        {
            if (!size || !tile || size % tile || !availableWidth || !availableHeight) return {};
            const unsigned side = continuous ? size / tile : 1;
            const unsigned extent = size / side;
            const unsigned limit = continuous ? tile : size / 2;
            return {(frame % side) * extent, ((frame / side) % side) * extent, extent,
                availableWidth < limit ? availableWidth : limit, availableHeight < limit ? availableHeight : limit};
        }
    };

    struct RayCloudHistory
    {
        unsigned stamp[9]{};
        float coverage{}, density{}, light{};

        bool Discontinuous(float c, float d, float l) const
        {
            return std::abs(c-coverage)>0.20f || std::abs(d-density)>0.35f || std::abs(l-light)>0.35f;
        }

        // HemisphereRay uses the inverse stereographic map. Water mirrors
        // the vertical component, curved vehicle surfaces span higher rays.
        unsigned Pick(unsigned frame, unsigned side, float x, float y, float z,
                      float sx, float sy, float sz, float wind, bool water, bool car) const
        {
            if (!side || side>3) return 0;
            const float scale = 1.f/(1.f+std::abs(z));
            const float sun = 1.f/(1.f+std::abs(sz));
            float best = -1.f;
            unsigned pick = 0;
            for (unsigned i=0;i<side*side;++i)
            {
                float u = (2.f*(i%side)+1.f)/side-1.f;
                float v = (2.f*(i/side)+1.f)/side-1.f;
                auto proximity = [&](float dx,float dy) {
                    return 1.f/(1.f+6.f*((dx-u)*(dx-u)+(dy-v)*(dy-v)));
                };
                const unsigned age = frame-stamp[i];
                float priority = (water ? 6.f : 3.f)*proximity(x*scale,y*scale)
                    + (car ? 4.f : 1.f)*proximity(x*0.5f,y*0.5f)
                    + (2.f+std::abs(light))*proximity(sx*sun,sy*sun);
                // Beyond one sweep, oldest wins. No tile can wait more
                // than two sweeps even with a rapidly changing heading.
                float score = float(age) + (age>=2*side*side ? 32.f :
                    priority*(1.f+0.25f*std::fmin(2.f,std::abs(wind))));
                if (score>best) { best=score; pick=i; }
            }
            return pick;
        }

        void Commit(unsigned frame, bool tile, unsigned index, float c, float d, float l)
        {
            if (tile && index<9) stamp[index]=frame;
            else for (auto& time : stamp) time=frame;
            coverage=c; density=d; light=l;
        }
    };

    // REFLECTION_MAP_COLOUR uses a displaced eye and stereographic UVs.
    // Share the same origin and axes between the cloud draw and the DXR capture.
    struct ExteriorHemisphere
    {
        // The game can draw the exterior map after the scene and skip
        // the next update at half rate. The same sky then serves two frames.
        static constexpr bool HasVehicleClouds(unsigned frame, unsigned drawn, bool interior, bool materialIds)
        {
            return materialIds && !interior && drawn && frame - drawn <= 2u;
        }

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

        // A sky from another camera can have a visibly displaced cloud base.
        bool NearEye(const float (&eye)[3]) const
        {
            const float dx = eye[0] - origin[0], dy = eye[1] - origin[1], dz = eye[2] - origin[2];
            return dx*dx + dy*dy + dz*dz <= 16.f * 16.f;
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
