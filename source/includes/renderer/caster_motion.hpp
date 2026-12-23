#pragma once

#include <cmath>
#include <cstdint>

namespace RenderScene
{
    // One moving caster of interest. XY are unjittered render pixels,
    // Z is view depth. The last components hold radius and focal length.
    struct CasterHint
    {
        float centre[4]{};
        float displacement[4]{};
        bool Active() const { return centre[3] > 0.f; }
    };

    struct CasterMotion
    {
        CasterHint hint{};
        float previous[3][4]{};
    };

    // Input rays use PrepareCameraReprojection with unit near distance.
    // Store homogeneous pixel XYW for (pixel X, pixel Y, inverse depth, 1).
    inline CasterMotion ProjectCaster(const double (&ray)[4][4], const double (&current)[4][4],
        const double (&previous)[4][4], const float (&centre)[3], const float (&old)[3],
        uint32_t width, uint32_t height, double focal, float radius)
    {
        if (!width || !height || !(focal > 0. && radius > 0.f)) return {};
        const double x = 0.5 * width, y = 0.5 * height;
        double clip[4]{}, shift[4]{}, distanceSq = 0.;
        for (int j = 0; j < 3; ++j)
        {
            const double move = double(old[j])-centre[j];
            distanceSq += move*move;
            for (int i = 0; i < 4; ++i)
            {
                clip[i] += current[j][i]*centre[j];
                shift[i] += previous[j][i]*move;
            }
        }
        // Reject pose mismatches and jumps, including stale history after a cut.
        if (!(distanceSq > 0.000025 && distanceSq < 16.)) return {};
        for (int i = 0; i < 4; ++i) clip[i] += current[3][i];
        if (!(clip[3] > 1. && clip[3] < 32.)) return {};
        CasterMotion result{{{float(x*(1.+clip[0]/clip[3])),float(y*(1.-clip[1]/clip[3])),float(clip[3]),radius},
                             {float(x*(shift[3]+shift[0])),float(y*(shift[3]-shift[1])),float(shift[3]),float(focal)}}};
        for (float f : result.hint.centre) if (!std::isfinite(f)) return {};
        for (float f : result.hint.displacement) if (!std::isfinite(f)) return {};
        for (int i = 0; i < 3; ++i)
        {
            double v[4]{};
            for (int j = 0; j < 4; ++j)
                v[j] = i == 0 ? x*(ray[j][3]+ray[j][0]) : i == 1 ? y*(ray[j][3]-ray[j][1]) : ray[j][3];
            auto& out = result.previous[i];
            out[0] = float(v[0]/x);
            out[1] = float(-v[1]/y);
            out[2] = float(v[3]);
            out[3] = float(v[2]-v[0]+v[1]);
            for (float f : out) if (!std::isfinite(f)) return {};
        }
        return result;
    }
}
