#pragma once

#include <algorithm>
#include <cmath>

namespace RenderScene
{
    // Depth along the camera's forward axis, in metres. The same padded
    // interval drives hardware bounds and the choice of vertex depth.
    struct LightDepthInterval
    {
        float first, last;

        bool CanInterpolate(float nearClip, float farClip) const
        {
            // The interpolation of w * log(w / near) is conservative only
            // in front of the eye. A back face clipped at either plane can
            // also disappear while the receiver is still visible.
            return first > nearClip && last < farClip;
        }

        LightDepthInterval Encoded(float nearClip, float farClip, float range) const
        {
            const float scale = 1.f / range;
            auto encode = [&](float distance)
            {
                if (distance <= nearClip) return 0.f;
                if (distance >= farClip) return 1.f;
                return std::clamp(std::log2(distance / nearClip) * scale, 0.f, 1.f);
            };
            return { encode(first), encode(last) };
        }
    };

    inline LightDepthInterval LightDepthExtent(float along, float radius)
    {
        const float reach = radius * 1.02f + 0.1f;
        return { along - reach, along + reach };
    }
}
