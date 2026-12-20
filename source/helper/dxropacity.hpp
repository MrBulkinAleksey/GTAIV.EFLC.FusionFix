#pragma once

#include "renderer/scene.hpp"
#include "dxrflags.hlsli"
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

    struct OpacitySpan { uint32_t first, count; };

    // Include bilinear neighbours at the coarsest sampled level. Keep the
    // interval one wrap ahead so the left neighbour never goes negative.
    // For generated mips, project it back through each area reduction.
    inline OpacitySpan OpacityInterval(uint32_t cell, uint32_t size, uint32_t reductions, bool compressed)
    {
        uint32_t level = (std::max)(1u,size >> reductions);
        uint32_t first = level + cell*level/8 - 1;
        uint32_t end = level + ((cell+1)*level+7)/8 + 1;
        while (reductions)
        {
            --reductions;
            const uint32_t parent = (std::max)(1u,size >> reductions);
            first = first * parent / level;
            end = (end * parent + level-1) / level;
            level = parent;
        }
        if (!compressed) return {first % size,(std::min)(size,end-first)};
        // A BC mip can end in a partial block. Wrap by texel extent before
        // converting to blocks, otherwise the final cells shift at odd sizes.
        const uint32_t blocks = (size+3)/4;
        auto block = [=](uint32_t x) { return x/size*blocks + (x%size)/4; };
        const uint32_t start = block(first);
        return {start % blocks,(std::min)(blocks,block(end-1)-start+1)};
    }

    template<class Read>
    inline void BuildOpacityMap(uint32_t (&words)[4], uint32_t width, uint32_t height, Read read,
        uint32_t reductions = 0, bool compressed = false, const uint32_t* prior = nullptr)
    {
        OpacitySpan columns[8];
        for (unsigned x = 0; x < 8; ++x) columns[x] = OpacityInterval(x,width,reductions,compressed);
        const uint32_t stride = compressed ? (width+3)/4 : width;
        const uint32_t lines = compressed ? (height+3)/4 : height;
        for (unsigned y = 0; y < 8; ++y)
        {
            const auto rows = OpacityInterval(y,height,reductions,compressed);
            // A mixed cell can never regain certainty at a later mip.
            const uint32_t mask = prior ? prior[y/2] >> (16*(y&1)) : 0xffffu;
            uint32_t row = 0;
            for (unsigned x = 0; x < 8; ++x)
            {
                unsigned state = (mask >> (2*x)) & 3u;
                uint32_t v = rows.first;
                for (uint32_t j = 0; state && j < rows.count; ++j)
                {
                    uint32_t u = columns[x].first;
                    for (uint32_t i = 0; state && i < columns[x].count; ++i)
                    {
                        state &= read(u,v);
                        if (++u == stride) u = 0;
                    }
                    if (++v == lines) v = 0;
                }
                row |= state << (2 * x);
            }
            if (y & 1u) words[y / 2] |= row << 16u;
            else words[y / 2] = row;
        }
    }

    // The shader and hardware opacity micromaps can only skip a sample if
    // every mip in the trilinear footprint agrees on the same extreme alpha.
    inline void BuildTextureOpacity(uint32_t (&words)[4], const RenderScene::TextureRecord& record,
        const uint8_t* pixels, uint32_t levels)
    {
        const auto bc = record.Flags & RenderScene::TextureFlags::FormatMask;
        const uint32_t count = bc ? (std::min)(levels,RenderScene::TextureUploadLevels(record)) : levels;
        const uint32_t last = (std::min)(count ? count-1 : 0u,uint32_t(DxrReflections::MaxCutoutMip));
        if (!bc)
        {
            BuildOpacityMap(words,record.Width,record.Height,[&](uint32_t x, uint32_t y)
            {
                const auto alpha = pixels[4*(y*record.Width+x)+3];
                return alpha == 0 ? 1u : alpha == 255 ? 2u : 0u;
            },last);
            return;
        }

        const uint32_t bytes = bc == RenderScene::TextureFlags::Bc1 ? 8u : 16u;
        for (uint32_t mip = 0; mip <= last; ++mip)
        {
            const uint32_t w = (std::max)(1u,record.Width >> mip);
            const uint32_t h = (std::max)(1u,record.Height >> mip);
            const uint32_t pitch = ((w+3)/4)*bytes;
            uint32_t coverage[4];
            BuildOpacityMap(coverage,w,h,[&](uint32_t x, uint32_t y)
            {
                return BlockOpacity(pixels + y*pitch + x*bytes,bc);
            },0,true,mip ? words : nullptr);
            std::memcpy(words,coverage,sizeof(coverage));
            if (!(words[0] | words[1] | words[2] | words[3])) break;
            pixels += ((h+3)/4)*pitch;
        }
    }
}
