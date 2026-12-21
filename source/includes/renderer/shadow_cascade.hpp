#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace RenderScene
{
    // Each of the four shader constants holds successive differences across
    // cascades. Decode in the same order as the game.
    inline float CascadeValue(const float* terms, int cascade)
    {
        float sum = terms[0];
        for (int i = 1; i <= cascade; ++i) sum += terms[i];
        return sum;
    }

    // CE 0x92d851 passes the receiver basis at +0x60 and zero depth
    // bias. CE 0x928a20 then replaces w with the signed distance from
    // this frame's origin along the light direction.
    inline void ShadowReceiverMatrix(const float* frame, float (&matrix)[16])
    {
        std::memcpy(matrix, frame + 0x60 / 4, sizeof(matrix));
        const float* light = frame + 0x250 / 4;
        const float* origin = frame + 0x260 / 4;
        for (int j = 0; j < 3; ++j) matrix[4 * j + 3] = -light[j];
        matrix[15] = origin[0] * light[0] + origin[1] * light[1] + origin[2] * light[2];
    }

    struct ShadowProjection
    {
        // World space to atlas UV and unconverted light depth. Keep the
        // products in double until after subtracting the two projections.
        double rows[3][4]{};

        static ShadowProjection Read(const float* frame, int cascade)
        {
            float matrix[16];
            ShadowReceiverMatrix(frame, matrix);
            ShadowProjection result;
            for (int axis = 0; axis < 2; ++axis)
            {
                const double scale = CascadeValue(frame + 4 * axis, cascade);
                for (int j = 0; j < 4; ++j)
                    result.rows[axis][j] = matrix[4 * j + axis] * scale;
                result.rows[axis][3] += CascadeValue(frame + 8 + 4 * axis, cascade);
            }
            for (int j = 0; j < 4; ++j) result.rows[2][j] = matrix[4 * j + 3];
            return result;
        }

        // Maximum error on the sphere about the camera is the centre
        // displacement plus the radius times the length of the gradient.
        bool Fits(const ShadowProjection& current, const float* camera, float reach, uint32_t side,
                  float& texels, float& depth) const
        {
            if (!(reach > 0) || !side) return false;
            texels = depth = 0;
            for (int axis = 0; axis < 3; ++axis)
            {
                const auto& a = rows[axis];
                const auto& b = current.rows[axis];
                double centre = a[3] - b[3], gradient = 0, norm = 0;
                for (int j = 0; j < 3; ++j)
                {
                    const double delta = a[j] - b[j];
                    centre += delta * camera[j];
                    gradient += delta * delta;
                    norm += b[j] * b[j];
                }
                if (!(norm > 0)) return false;
                const double error = std::abs(centre) + reach * std::sqrt(gradient);
                if (!std::isfinite(error)) return false;
                if (axis == 2) depth = float(error / std::sqrt(norm));
                else texels = std::max(texels, float(error * side * (axis == 0 ? 4 : 1)));
            }
            return texels <= 0.5f && depth <= 0.05f;
        }
    };
}
