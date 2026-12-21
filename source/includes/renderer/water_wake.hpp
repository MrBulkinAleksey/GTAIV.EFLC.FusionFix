#pragma once

#include <cstdint>

namespace RenderScene
{
    // Game time can pause, wrap or jump after a load. Use consecutive
    // frames to detect cuts and a separate 10 Hz clock for wake impulses.
    class WaterWakeClock
    {
        uint32_t previous = 0, sampled = 0;
        bool started = false;

    public:
        struct Step { bool reset, sample; };

        Step Advance(uint32_t now, bool continuous)
        {
            const bool reset = !started || !continuous || now - previous > 500u;
            previous = now;
            started = true;
            if (reset) sampled = now;
            else
            {
                const uint32_t elapsed = now - sampled;
                if (elapsed < 100u) return {false, false};
                // Retain the fractional interval without replaying missed
                // impulses at the same position after a slow frame.
                sampled = now - elapsed % 100u;
            }
            return {reset, true};
        }
    };
}
