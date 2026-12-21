#pragma once

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include "dxrflags.hlsli"

namespace DxrReflections
{
    // One ballistic cluster per impulse. Launch velocities survive camera
    // motion and sorting, while drift follows the current wind.
    class SprayCluster
    {
        struct Velocity { float x, y, z; };
        Velocity velocities[6]{};
        bool launched = false;

    public:
        struct Drop { float x, y, z, opacity; };
        using Drops = Drop[6];

        void Launch(float x, float y, uint32_t born, bool hull, float heading)
        {
            if (launched) return;
            launched = true;
            uint32_t seed = Hash((born & 65535u) ^ std::bit_cast<uint32_t>(x) ^ Hash(std::bit_cast<uint32_t>(y)));
            auto random = [&] {
                seed = Hash(seed);
                return float(seed >> 8) * (1.f / 16777216.f);
            };
            // Retain the original angular quantisation for existing wakes.
            const float axis = float(uint32_t((heading+3.141593f)*5215.f) & 32767u)/5215.f-3.141593f;
            for (unsigned k = 0; k < 6; ++k)
            {
                float angle = random()*6.2831853f;
                if (hull) angle = axis + ((k&1u) ? 1.f : -1.f)*(1.3f+angle*0.18f);
                const float speed = 1.2f + random()*1.8f;
                velocities[k] = {std::cos(angle)*speed,std::sin(angle)*speed,2.1f+random()*2.1f};
            }
        }

        // A zero return means the cluster needs no tile or pixel budget.
        float Sample(float t, float amplitude, const float* wind, Drops& out) const
        {
            const float power = std::clamp(amplitude*10.f,0.f,1.f);
            const float gain = power * FadeAtLimit(t,0.45f,0.8f);
            const float drift = 0.25f * std::clamp(wind[2],0.f,1.f);
            float maxSq = 0.f;
            for (unsigned k = 0; k < 6; ++k)
            {
                const auto& v = velocities[k];
                const float height = v.z*t*power-4.905f*t*t;
                if (height <= 0.f || gain <= 0.f)
                {
                    out[k] = {};
                    continue;
                }
                const float dx = (v.x + wind[0]*drift)*t;
                const float dy = (v.y + wind[1]*drift)*t;
                out[k] = {dx,dy,height,gain * FadeAtLimit(-height,-0.12f,0.f)};
                maxSq = (std::max)(maxSq,dx*dx + dy*dy + height*height);
            }
            return maxSq > 0.f ? std::sqrt(maxSq) + SprayDropRadius(t) + 0.001f : 0.f;
        }
    };
}
