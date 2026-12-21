#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace RenderScene
{
    // The local XY outline stays on the glass. Aim the optical axis so a
    // ray from this eye through the centre reflects along the target.
    // The supplied physical normal is also the fallback at grazing angles.
    inline void AimReflector(const float* eye, const float* centre, const float* target, float (&normal)[3])
    {
        float toEye[3]{}, eye2 = 0.f, target2 = 0.f;
        for (int j = 0; j < 3; ++j)
        {
            toEye[j] = eye[j] - centre[j];
            eye2 += toEye[j]*toEye[j];
            target2 += target[j]*target[j];
        }
        if (!(eye2 >= 0.0025f && target2 > 1e-8f) || !std::isfinite(eye2 + target2)) return;
        const float eyeLength = std::sqrt(eye2), targetLength = std::sqrt(target2);
        float bisector[3]{}, length2 = 0.f, facing = 0.f;
        for (int j = 0; j < 3; ++j)
        {
            bisector[j] = toEye[j]/eyeLength + target[j]/targetLength;
            length2 += bisector[j]*bisector[j];
            facing += bisector[j]*normal[j];
        }
        const float length = std::sqrt(length2);
        if (!(length >= 1e-3f && facing > 0.2f*length)) return;
        for (int j = 0; j < 3; ++j) normal[j] = bisector[j]/length;
    }

    inline void AimInset(const float* eye, const float* target, float (&transform)[3][4])
    {
        float centre[3], normal[3];
        for (int i = 0; i < 3; ++i)
        {
            centre[i] = transform[i][3];
            normal[i] = transform[i][2];
        }
        AimReflector(eye,centre,target,normal);
        for (int i = 0; i < 3; ++i) transform[i][2] = normal[i];
    }

    using ReflectorTiles = std::array<uint32_t,72>; // 64 x 36 bits

    // The host can skip the HDR copy only when the renderer would
    // cover no tiles. Test the same clipped outline with no mask output.
    inline bool ProjectReflector(const float (&transform)[3][4], const float* eye,
        const float (&worldToClip)[4][4], ReflectorTiles* tiles = nullptr)
    {
        float facing = 0.f;
        for (int k=0; k<3; ++k)
            facing += (eye[k]-transform[k][3])*transform[k][2];
        if (!(facing > 0.f)) return false;
        float x0=65, x1=-1, y0=37, y1=-1;
        struct Clip { float x, y, w; } corners[4];
        for (int i=0; i<4; ++i)
        {
            float p[3];
            for (int k=0; k<3; ++k)
            {
                const auto& m = transform[k];
                p[k] = (m[3]-eye[k]) + ((i&1) ? m[0] : -m[0]) + ((i&2) ? m[1] : -m[1]);
            }
            const auto project = [&](int row) {
                // Project relative directions as in RelativeWorldAt.
                const auto& r = worldToClip[row];
                return r[0]*p[0]+r[1]*p[1]+r[2]*p[2];
            };
            corners[i] = {project(0),project(1),project(3)};
        }
        // Clip edges before division. A side mirror passing behind
        // the eye should not enable queries across the whole screen.
        const auto include = [&](Clip p) {
            const float x = 32.f*(1.f+p.x/p.w);
            const float y = 18.f*(1.f-p.y/p.w);
            x0=(std::min)(x0,x); x1=(std::max)(x1,x);
            y0=(std::min)(y0,y); y1=(std::max)(y1,y);
        };
        constexpr float front = 0.001f;
        for (int i=0; i<4; ++i)
        {
            const auto a = corners[i];
            if (!(a.w >= front)) continue;
            include(a);
            for (int axis : {1,2})
            {
                const auto b = corners[i^axis];
                if (!(b.w < front)) continue;
                const float t = (a.w-front)/(a.w-b.w);
                include({a.x+t*(b.x-a.x),a.y+t*(b.y-a.y),front});
            }
        }
        x0 = (std::max)(0.f,x0-0.1f);
        y0 = (std::max)(0.f,y0-0.1f);
        x1 = (std::min)(64.f,x1+0.1f);
        y1 = (std::min)(36.f,y1+0.1f);
        if (x0 >= 64.f || y0 >= 36.f || x1 < x0 || y1 < y0) return false;
        if (tiles)
        {
            for (int y=int(y0); y<=int(y1) && y<36; ++y)
                for (int x=int(x0); x<=int(x1) && x<64; ++x)
                    (*tiles)[2*y+x/32] |= 1u << (x&31);
        }
        return true;
    }
}
