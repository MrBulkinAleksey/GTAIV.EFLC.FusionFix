#pragma once

#include <bit>
#include <cstdint>

namespace RenderScene
{
    // Decode the low channel of a packed half2. Preserve signed zero and
    // non-finite values for capture diagnostics and geometry validation.
    constexpr float DecodeHalf(uint32_t word)
    {
        const uint32_t sign = (word & 0x8000u) << 16;
        const uint32_t exponent = (word >> 10) & 31u;
        const uint32_t mantissa = word & 1023u;
        if (!exponent)
            return std::bit_cast<float>(sign | std::bit_cast<uint32_t>(float(mantissa)*0x1p-24f));
        const uint32_t biased = exponent == 31u ? 255u : exponent + 112u;
        return std::bit_cast<float>(sign | (biased << 23) | (mantissa << 13));
    }

    constexpr bool FiniteHalf2(uint32_t word)
    {
        return (word & 0x7c00u) != 0x7c00u && (word & 0x7c000000u) != 0x7c000000u;
    }

    // Already packed host streams follow the same per-channel fallback.
    constexpr uint32_t SanitizeHalfUVs(uint32_t word)
    {
        if ((word & 0x7c00u) == 0x7c00u) word &= 0xffff0000u;
        if ((word & 0x7c000000u) == 0x7c000000u) word &= 0xffffu;
        return word;
    }

    // UVs must remain finite. Round to nearest, ties to even, including
    // the boundary between the largest subnormal and the first normal.
    constexpr uint32_t PackHalfUV(float value)
    {
        const uint32_t bits = std::bit_cast<uint32_t>(value);
        const uint32_t sign = (bits >> 16) & 0x8000u;
        const uint32_t magnitude = bits & 0x7fffffffu;
        if (magnitude >= 0x7f800000u) return 0;
        if (magnitude >= 0x477fe000u) return sign | 0x7bffu;
        const uint32_t exponent = magnitude >> 23;
        if (exponent < 102u) return sign;
        if (exponent < 113u)
        {
            const uint32_t shift = 126u - exponent;
            const uint32_t mantissa = (magnitude & 0x7fffffu) | 0x800000u;
            const uint32_t bias = (1u << (shift-1u)) - 1u + ((mantissa >> shift) & 1u);
            return sign | ((mantissa + bias) >> shift);
        }
        const uint32_t bias = 4095u + ((magnitude >> 13) & 1u);
        return sign | ((magnitude - 0x38000000u + bias) >> 13);
    }

    constexpr uint32_t PackHalf2(float u, float v)
    {
        return PackHalfUV(u) | (PackHalfUV(v) << 16);
    }
}
