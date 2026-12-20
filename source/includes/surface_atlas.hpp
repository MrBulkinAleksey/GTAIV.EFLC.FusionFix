#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

// The game and helper generate the same four wrapping slices. Separate mip
// chains keep a road from sampling its neighbour at a tile boundary.
namespace SurfaceAtlas
{
    constexpr unsigned Side = 256, Levels = 5, Count = 4;
    constexpr unsigned SliceWords = 65536 + 16384 + 4096 + 1024 + 256;
    constexpr unsigned Bytes = Count * SliceWords * 4;
    struct Profile
    {
        float roughness, wetRoughness, reflectance;
        float debug[3];
    };
    constexpr Profile Profiles[Count] = {
        {0.82f, 0.32f, 0.04f, {0.08f,0.35f,1.f}}, // asphalt
        {0.78f, 0.40f, 0.04f, {0.1f,0.9f,0.8f}},  // concrete
        {0.95f, 0.65f, 0.04f, {0.9f,0.55f,0.1f}}, // soil
        {0.84f, 0.48f, 0.04f, {0.9f,0.12f,0.2f}}  // brick
    };

    inline float Grain(unsigned x, unsigned y, unsigned seed)
    {
        unsigned h = x * 0x9e3779b9u ^ y * 0x85ebca6bu ^ seed;
        h ^= h >> 16;
        h *= 0x7feb352du;
        h ^= h >> 15;
        h *= 0x846ca68bu;
        return float((h ^ (h >> 16)) & 65535u) / 65535.f - 0.5f;
    }

    inline float Noise(unsigned x, unsigned y, unsigned step, unsigned seed)
    {
        const unsigned mask = Side / step - 1;
        const auto sample = [&](unsigned i, unsigned j) {
            return Grain((x / step + i) & mask, (y / step + j) & mask, seed);
        };
        const auto blend = [step](unsigned i, float a, float b) {
            const float t = float(i % step) / step;
            return a + (b-a)*t*t*(3.f-2.f*t);
        };
        return blend(y, blend(x,sample(0,0),sample(1,0)), blend(x,sample(0,1),sample(1,1)));
    }

    // A8R8G8B8: signed slopes in RG, roughness variation in B, relief in A.
    // Keep brick courses and road markings in the original diffuse texture.
    inline void Generate(unsigned slice, uint32_t* dst)
    {
        std::vector<float> heights(Side * Side);
        for (unsigned y = 0; y < Side; ++y)
            for (unsigned x = 0; x < Side; ++x)
            {
                const float grain = Grain(x,y,131u+slice);
                const float chips = Noise(x,y,slice == 3u ? 4u : 2u,71u+slice);
                const float clumps = Noise(x,y,16,19u+slice);
                float h;
                switch (slice)
                {
                case 0: h = 0.46f*grain + 0.62f*chips + 0.18f*clumps; break;
                case 1: h = 0.13f*grain + 0.18f*clumps - (chips < -0.36f ? 0.24f : 0.f); break;
                case 2: h = 0.26f*grain + 0.42f*chips + 0.7f*clumps; break;
                default: h = 0.28f*grain + 0.43f*chips + 0.22f*clumps; break;
                }
                heights[y*Side+x] = h;
            }
        const auto at = [&](unsigned x, unsigned y) { return heights[(y%Side)*Side + x%Side]; };
        const auto pack = [](float f) { return uint32_t(std::clamp(f+0.5f,0.f,1.f)*255.f+0.5f); };
        for (unsigned y = 0; y < Side; ++y)
            for (unsigned x = 0; x < Side; ++x)
            {
                const float dx = at(x-1,y)-at(x+1,y), dy = at(x,y-1)-at(x,y+1);
                const float h = at(x,y);
                dst[y*Side+x] = (pack(h)<<24) | (pack(dx)<<16) | (pack(dy)<<8) | pack(-0.75f*h);
            }
        for (unsigned level = 1; level < Levels; ++level)
        {
            const unsigned n = Side >> level;
            auto* next = dst + 4*n*n;
            for (unsigned y = 0; y < n; ++y)
                for (unsigned x = 0; x < n; ++x)
                {
                    const auto* p = dst + 4*y*n + 2*x;
                    const auto mean = [&](unsigned shift) {
                        auto c = [&](unsigned i) { return (p[i] >> shift) & 255u; };
                        return ((c(0)+c(1)+c(2*n)+c(2*n+1)+2u)/4u) << shift;
                    };
                    next[y*n+x] = mean(0) | mean(8) | mean(16) | mean(24);
                }
            dst = next;
        }
    }

    // One immutable copy per process, shared by texture uploads and relief
    // sampling. Keep it across device resets and helper scene rebuilds.
    inline const std::vector<uint32_t>& Pixels()
    {
        static const auto pixels = []
        {
            std::vector<uint32_t> data(SliceWords*Count);
            for (unsigned i = 0; i < Count; ++i)
                Generate(i,data.data()+i*SliceWords);
            return data;
        }();
        return pixels;
    }
}
