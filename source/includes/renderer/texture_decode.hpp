#pragma once

#include <cstddef>
#include <cstdint>

namespace RenderScene
{
    // Convert directly into a tightly packed RGBA upload. The producer owns
    // both buffers and guards reads from transient game or driver memory.
    inline bool DecodeBgra(const uint8_t* src, uint32_t pitch, uint32_t width, uint32_t height,
        uint32_t outW, uint32_t outH, uint8_t* dst, bool opaque)
    {
        if (!src || !dst || !outW || !outH || outW > width || outH > height ||
            width > UINT16_MAX || height > UINT16_MAX || pitch < width*4u)
            return false;
        const uint64_t bytes = uint64_t(height-1)*pitch + width*4u;
        if (bytes > UINTPTR_MAX - reinterpret_cast<uintptr_t>(src)) return false;

        for (uint32_t y = 0; y < outH; ++y)
        {
            const auto* row = src + size_t(y*height/outH)*pitch;
            auto* out = dst + size_t(y)*outW*4;
            const auto pixel = [opaque](const uint8_t* in, uint8_t* rgba) {
                rgba[0] = in[2];
                rgba[1] = in[1];
                rgba[2] = in[0];
                rgba[3] = opaque ? 255 : in[3];
            };
            // The chosen mip often matches the output width exactly.
            if (width == outW)
                for (uint32_t x = 0; x < outW; ++x)
                    pixel(row + x*4, out + x*4);
            else
                for (uint32_t x = 0; x < outW; ++x)
                    pixel(row + (x*width/outW)*4, out + x*4);
        }
        return true;
    }
}
