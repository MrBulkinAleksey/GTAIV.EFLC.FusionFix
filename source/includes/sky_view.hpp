#pragma once

#include <cmath>
#include <cstdint>

namespace GtaIV
{
    enum class SkyUpdate { Reuse, View, SideAndView, All };

    // The atmosphere table is in sun-relative coordinates. Camera rotation,
    // azimuth and exposure only affect how the game samples the result.
    struct SkyViewInputs
    {
        float sunHeight{}, haze{};
        float colour[3]{}, azimuth[4]{};
        bool horizonPalette{};

        constexpr bool operator==(const SkyViewInputs&) const = default;

        SkyUpdate Plan(const SkyViewInputs& last, uint32_t viewAge, float tableHaze,
            uint32_t tableAge, bool haveSide) const
        {
            // Refresh the base tables after a gap, a 2% haze change or
            // 300 frames, even if the sky colour has stayed constant.
            if (viewAge > 2 || tableHaze < 0.f || std::abs(haze - tableHaze) > 0.02f * tableHaze ||
                tableAge >= 300)
                return SkyUpdate::All;
            if (*this == last) return SkyUpdate::Reuse;
            // SideRadiance integrates only the atmosphere and the sun.
            if (haveSide && sunHeight == last.sunHeight && haze == last.haze)
                return SkyUpdate::View;
            return SkyUpdate::SideAndView;
        }
    };
}
