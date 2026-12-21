#pragma once

#include "scene.hpp"
#include <algorithm>
#include <cstring>
#include <cstddef>
#include <cstdint>

namespace RenderScene
{
    inline bool TextureOutputFits(uint32_t width, uint32_t height, uint32_t outW, uint32_t outH, uint8_t* dst)
    {
        return dst && outW && outH && outW <= width && outH <= height &&
            width <= UINT16_MAX && height <= UINT16_MAX &&
            uint64_t(outW)*outH*4u <= UINTPTR_MAX - reinterpret_cast<uintptr_t>(dst);
    }

    inline bool TextureRowsFit(const uint8_t* src, uint32_t pitch, uint32_t rows, uint32_t rowBytes)
    {
        if (!src || !rows) return false;
        const uint64_t bytes = uint64_t(rows-1)*pitch + rowBytes;
        return pitch >= rowBytes && bytes <= UINTPTR_MAX - reinterpret_cast<uintptr_t>(src);
    }

    // Convert directly into a tightly packed RGBA upload. The producer owns
    // both buffers and guards reads from transient game or driver memory.
    inline bool DecodeBgra(const uint8_t* src, uint32_t pitch, uint32_t width, uint32_t height,
        uint32_t outW, uint32_t outH, uint8_t* dst, bool opaque)
    {
        if (!TextureOutputFits(width,height,outW,outH,dst) || !TextureRowsFit(src,pitch,height,width*4u))
            return false;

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

    inline void DecodeRgb565(uint16_t c, uint8_t out[3])
    {
        const uint32_t r = (c >> 11) & 31u;
        const uint32_t g = (c >> 5) & 63u;
        const uint32_t b = c & 31u;
        out[0] = static_cast<uint8_t>((r << 3) | (r >> 2));
        out[1] = static_cast<uint8_t>((g << 2) | (g >> 4));
        out[2] = static_cast<uint8_t>((b << 3) | (b >> 2));
    }

    inline uint32_t BcColorPalette(const uint8_t* block, uint8_t (&pal)[4][4], bool allowTransparent)
    {
        const uint16_t c0 = uint16_t(block[0]) | (uint16_t(block[1]) << 8);
        const uint16_t c1 = uint16_t(block[2]) | (uint16_t(block[3]) << 8);
        DecodeRgb565(c0, pal[0]); pal[0][3] = 255;
        DecodeRgb565(c1, pal[1]); pal[1][3] = 255;
        if (!allowTransparent || c0 > c1)
        {
            for (int c = 0; c < 3; ++c)
            {
                pal[2][c] = static_cast<uint8_t>((2 * int(pal[0][c]) + int(pal[1][c]) + 1) / 3);
                pal[3][c] = static_cast<uint8_t>((int(pal[0][c]) + 2 * int(pal[1][c]) + 1) / 3);
            }
            pal[2][3] = 255;
            pal[3][3] = 255;
        }
        else
        {
            for (int c = 0; c < 3; ++c)
                pal[2][c] = static_cast<uint8_t>((int(pal[0][c]) + int(pal[1][c])) / 2);
            pal[2][3] = 255;
            std::memset(pal[3],0,4);
        }
        return uint32_t(block[4]) | (uint32_t(block[5]) << 8) |
            (uint32_t(block[6]) << 16) | (uint32_t(block[7]) << 24);
    }

    inline uint64_t Bc3AlphaPalette(const uint8_t* alphaBlock, uint8_t (&pal)[8])
    {
        const uint32_t a0 = alphaBlock[0];
        const uint32_t a1 = alphaBlock[1];
        pal[0] = static_cast<uint8_t>(a0);
        pal[1] = static_cast<uint8_t>(a1);
        if (a0 > a1)
        {
            for (uint32_t i = 1; i <= 6; ++i)
                pal[1 + i] = static_cast<uint8_t>(((7u - i) * a0 + i * a1 + 3u) / 7u);
        }
        else
        {
            for (uint32_t i = 1; i <= 4; ++i)
                pal[1 + i] = static_cast<uint8_t>(((5u - i) * a0 + i * a1 + 2u) / 5u);
            pal[6] = 0;
            pal[7] = 255;
        }
        uint64_t bits = 0;
        for (int i = 0; i < 6; ++i)
            bits |= uint64_t(alphaBlock[2 + i]) << (i * 8);
        return bits;
    }

    // For reduced maps, expand only the texels touched by the filter.
    // The alpha and colour tables are constant across each 4x4 block.
    inline bool DecodeBc(const uint8_t* src, uint32_t pitch, uint32_t width, uint32_t height,
        uint32_t format, uint32_t outW, uint32_t outH, uint8_t* dstRgba, bool lens)
    {
        namespace F = TextureFlags;
        if (!TextureOutputFits(width,height,outW,outH,dstRgba) ||
            (format != F::Bc1 && format != F::Bc2 && format != F::Bc3)) return false;
        const uint32_t blockBytes = format == F::Bc1 ? 8u : 16u;
        if (!TextureRowsFit(src,pitch,(height+3u)/4u,((width+3u)/4u)*blockBytes)) return false;
        // Exact 2x and 4x lens footprints never cross a block boundary.
        const uint32_t side = lens && width == outW * 2 && height == outH * 2 ? 2u :
            lens && width == outW * 4 && height == outH * 4 ? 4u : 1u;
        for (uint32_t y = 0; y < outH;)
        {
            const uint32_t by = (y * height / outH) / 4;
            const uint32_t endY = (std::min)(outH, ((by + 1) * 4 * outH + height - 1) / height);
            for (uint32_t x = 0; x < outW;)
            {
                const uint32_t bx = (x * width / outW) / 4;
                const uint32_t endX = (std::min)(outW, ((bx + 1) * 4 * outW + width - 1) / width);
                const auto* block = src + size_t(by)*pitch + bx*blockBytes;
                uint8_t colors[4][4], alpha[8]{};
                const uint32_t indices = BcColorPalette(block + (blockBytes-8),colors,format == F::Bc1);
                const uint64_t codes = format == F::Bc3 ? Bc3AlphaPalette(block,alpha) : 0;
                const auto color = [&](uint32_t i) { return colors[(indices >> (2*i)) & 3u]; };
                const auto coverage = [&](uint32_t i) -> uint32_t {
                    if (format == F::Bc1) return color(i)[3];
                    if (format == F::Bc2) return ((block[i/2] >> ((i&1u)*4)) & 15u)*17u;
                    return alpha[(codes >> (3*i)) & 7u];
                };
                for (auto v = y; v < endY; ++v)
                {
                    const auto row = ((height == outH ? v : v*height/outH) & 3u)*4u;
                    for (auto u = x; u < endX; ++u)
                    {
                        const auto i = row + ((width == outW ? u : u*width/outW) & 3u);
                        auto* dst = dstRgba + (size_t(v)*outW + u)*4;
                        if (side == 1)
                        {
                            std::memcpy(dst,color(i),4);
                            if (format != F::Bc1) dst[3] = uint8_t(coverage(i));
                            continue;
                        }
                        // Prevent transparent neighbours from tinting thin signals.
                        uint32_t sum[4]{};
                        for (uint32_t dy = 0; dy < side; ++dy)
                            for (uint32_t dx = 0; dx < side; ++dx)
                            {
                                const auto j = i + dy*4 + dx;
                                const auto a = coverage(j);
                                const auto* rgb = color(j);
                                for (int c = 0; c < 3; ++c) sum[c] += a*rgb[c];
                                sum[3] += a;
                            }
                        for (int c = 0; c < 3; ++c)
                            dst[c] = uint8_t(sum[3] ? (sum[c] + sum[3]/2)/sum[3] : 0);
                        dst[3] = uint8_t((sum[3] + side*side/2)/(side*side));
                    }
                }
                x = endX;
            }
            y = endY;
        }
        return true;
    }
}
