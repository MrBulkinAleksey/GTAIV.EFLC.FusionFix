#pragma once

#include <cmath>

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
}
