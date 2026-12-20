#pragma once

#include "renderer/scene.hpp"
#include <algorithm>
#include <cstdint>
#include <cstring>

namespace DxrScene
{
    // Bit 0 means entirely transparent, bit 1 entirely opaque. Mixed
    // footprints use the regular alpha test. Input is a validated BC block.
    inline unsigned BlockOpacity(const uint8_t* blk, uint32_t bcFormat)
    {
        if (bcFormat == RenderScene::TextureFlags::Bc1)
        {
            const uint16_t c0 = uint16_t(blk[0]) | (uint16_t(blk[1]) << 8);
            const uint16_t c1 = uint16_t(blk[2]) | (uint16_t(blk[3]) << 8);
            if (c0 > c1) return 2u;
            // Each 11 selector denotes a transparent pixel in three-colour mode.
            uint32_t bits;
            std::memcpy(&bits,blk + 4,sizeof(bits));
            const uint32_t transparent = bits & (bits >> 1u) & 0x55555555u;
            return !transparent ? 2u : transparent == 0x55555555u ? 1u : 0u;
        }
        if (bcFormat == RenderScene::TextureFlags::Bc2)
        {
            uint64_t a = 0;
            std::memcpy(&a, blk, 8);
            if (a == 0ull) return 1u;
            if (a == ~0ull) return 2u;
            return 0u;
        }
        const uint8_t a0 = blk[0], a1 = blk[1];
        uint64_t bits = 0;
        std::memcpy(&bits, blk + 2, 6);
        // With identical extreme endpoints only the opposite explicit
        // alpha (selector 6 or 7) needs a fallback. Test all 16 at once.
        if (a0 == a1 && (a0 == 255 || a0 == 0))
        {
            constexpr uint64_t lowBits = 0x249249249249ull;
            const uint64_t explicitAlpha = (bits >> 1u) & (bits >> 2u) & lowBits;
            if (explicitAlpha & (a0 ? ~bits : bits)) return 0u;
            return a0 ? 2u : 1u;
        }
        unsigned st = 3u;
        for (int k = 0; k < 16 && st; ++k, bits >>= 3)
        {
            const unsigned c = unsigned(bits & 7u);
            uint32_t alpha;
            if (c == 0u) alpha = a0;
            else if (c == 1u) alpha = a1;
            else if (a0 > a1) alpha = ((8u - c) * a0 + (c - 1u) * a1 + 3u) / 7u;
            else if (c == 6u) alpha = 0u;
            else if (c == 7u) alpha = 255u;
            else alpha = ((6u - c) * a0 + (c - 1u) * a1 + 2u) / 5u;
            st &= alpha == 0u ? 1u : alpha == 255u ? 2u : 0u;
        }
        return st;
    }

    // One 8x8, two-bit map per texture. Each cell includes a one-sample
    // border for bilinear filtering. Walk wrapped intervals in texels or
    // compressed blocks and never scan a tiny dimension more than once.
    template<class Read>
    inline void BuildOpacityMap(uint32_t (&words)[4], uint32_t width, uint32_t height, Read read)
    {
        struct Span { uint32_t first, count; };
        auto interval = [](uint32_t cell, uint32_t size) -> Span
        {
            const uint32_t first = cell * size / 8;
            const uint32_t end = ((cell + 1) * size + 7) / 8;
            return { first ? first - 1 : size - 1, (std::min)(size, end - first + 2) };
        };
        Span columns[8];
        for (unsigned x = 0; x < 8; ++x) columns[x] = interval(x,width);
        for (unsigned y = 0; y < 8; ++y)
        {
            const Span rows = interval(y,height);
            uint32_t row = 0;
            for (unsigned x = 0; x < 8; ++x)
            {
                unsigned state = 3u;
                uint32_t v = rows.first;
                for (uint32_t j = 0; state && j < rows.count; ++j)
                {
                    uint32_t u = columns[x].first;
                    for (uint32_t i = 0; state && i < columns[x].count; ++i)
                    {
                        state &= read(u,v);
                        if (++u == width) u = 0;
                    }
                    if (++v == height) v = 0;
                }
                row |= state << (2 * x);
            }
            if (y & 1u) words[y / 2] |= row << 16u;
            else words[y / 2] = row;
        }
    }
}
