#pragma once

#include <cstdint>

namespace RenderScene
{
    // CPU Hi-Z levels round their dimensions up. The parent of the
    // last texel is therefore valid even on an odd grid. Clamp only
    // once, before halving the inclusive texel bounds.
    struct OcclusionRect
    {
        int x0, x1, y0, y1;
        int level = 0;

        static constexpr int Texel(float uv, float scale, int size)
        {
            if (!(uv > 0.f)) return 0;
            if (uv >= 1.f) return size - 1;
            const int index = int(uv * scale);
            return index < size ? index : size - 1;
        }

        static constexpr OcclusionRect Select(float minU, float maxU, float minV, float maxV,
            float scaleU, float scaleV, int width, int height, int levels)
        {
            OcclusionRect rect{Texel(minU,scaleU,width),Texel(maxU,scaleU,width),
                Texel(minV,scaleV,height),Texel(maxV,scaleV,height)};
            while ((rect.x1 - rect.x0 >= 4 || rect.y1 - rect.y0 >= 4) && rect.level + 1 < levels)
            {
                rect.x0 >>= 1;
                rect.x1 >>= 1;
                rect.y0 >>= 1;
                rect.y1 >>= 1;
                ++rect.level;
            }
            return rect;
        }
    };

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
