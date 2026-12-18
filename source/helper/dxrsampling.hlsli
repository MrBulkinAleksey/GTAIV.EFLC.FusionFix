// Digital net for the three camera segments and primary sun disk.
// Generate the point once per frame. Only the pixel scramble runs on GPU.
#ifdef __cplusplus
#pragma once
#include <array>
#include <bit>
#include <cstdint>

namespace DxrReflections
{
    using CameraPoint = std::array<uint32_t,8>;
    static_assert(sizeof(CameraPoint)==32);

    namespace CameraNet
    {
        struct Polynomial
        {
            unsigned degree, coefficients;
            uint32_t initial[5];
        };

        // The middle coefficients are ordered from high to low degree.
        // Each initial direction numerator is odd and fits its column.
        inline constexpr Polynomial Polynomials[]={
            {1,0,{1}}, {2,1,{1,3}}, {3,1,{1,3,1}}, {3,2,{1,1,1}},
            {4,1,{1,1,3,3}}, {4,4,{1,3,5,13}}, {5,2,{1,1,5,5,17}}
        };

        inline constexpr auto Directions=[] {
            std::array<CameraPoint,32> table{};
            for (unsigned i=0;i<32;++i)
            {
                table[i][0]=1u<<(31-i);
                for (unsigned d=1;d<8;++d)
                {
                    const auto& p=Polynomials[d-1];
                    if (i<p.degree)
                    {
                        table[i][d]=p.initial[i]<<(31-i);
                        continue;
                    }
                    uint32_t v=table[i-p.degree][d];
                    v ^= v>>p.degree;
                    for (unsigned j=1;j<p.degree;++j)
                        if ((p.coefficients>>(p.degree-1-j))&1u) v ^= table[i-j][d];
                    table[i][d]=v;
                }
            }
            return table;
        }();
    }

    inline constexpr CameraPoint CameraSobol(uint32_t serial)
    {
        // Permute within aligned binary blocks. Rotate the low three
        // index bits across octets so fixed checker phases also vary.
        uint32_t index=serial^(serial>>3u);
        index ^= index>>1u;
        CameraPoint point{};
        for (;index;index&=index-1u)
        {
            const auto& column=CameraNet::Directions[std::countr_zero(index)];
            for (unsigned d=0;d<8;++d) point[d]^=column[d];
        }
        return point;
    }

    inline constexpr unsigned NoiseSliceBytes=32u*32u*2u;
    inline constexpr unsigned NoiseFrameOffset(unsigned serial)
    {
        return (serial&63u)*NoiseSliceBytes;
    }

    inline constexpr unsigned BluePairIndex(unsigned x, unsigned y, unsigned pair)
#else
uint BluePairIndex(uint x, uint y, uint pair)
#endif
{
    // Fixed translations preserve the temporal neighbourhood at each pixel.
    return ((x+13u*pair)&31u) | (((y+7u*pair)&31u)<<5u);
}

#ifdef __cplusplus
    inline constexpr unsigned CameraScramble(unsigned value, unsigned seed)
#else
uint CameraScramble(uint value, uint seed)
#endif
{
    // Invertible triangular digital scramble and shift. A bit can
    // depend only on itself and more significant bits of the sample.
    value ^= (value>>1u)&seed;
    value ^= (value>>3u)&(seed*0x85ebca6bu);
    value ^= (value>>7u)&(seed*0xc2b2ae35u);
    return value^seed;
}
#ifdef __cplusplus
}
#endif
