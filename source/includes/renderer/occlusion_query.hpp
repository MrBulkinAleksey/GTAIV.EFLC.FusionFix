#pragma once

#include <cstdint>

namespace RenderScene
{
    // Collect a frame's draws in submission order. A positive result
    // proves visibility even when the query pool missed another draw.
    // Zero is conclusive only when every draw was measured.
    struct OcclusionBatch
    {
        uint32_t issued = 0, received = 0;
        uint64_t pixels = 0;
        bool incomplete = false;

        constexpr void Collect(uint32_t count)
        {
            pixels += count;
            ++received;
        }

        constexpr int64_t VisiblePixels() const
        {
            if (!issued || received != issued || (incomplete && !pixels)) return -1;
            return int64_t(pixels);
        }
    };
}
