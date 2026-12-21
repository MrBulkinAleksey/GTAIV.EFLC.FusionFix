#pragma once

namespace RenderScene
{
    // One snapshot from generation preparation through the pre-HUD draw.
    // Only parameters that affect the output shader enter the comparison.
    struct DisplayTransfer
    {
        bool hdr;
        int gamma;
        float paperWhite, peak, rollOffStart;

        static constexpr DisplayTransfer FromSettings(bool hdr, int gamma, float white, float peak, float rollOff)
        {
            if (!hdr) return { false, gamma, 0.f, 0.f, 0.f };
            // The curve cannot end below paper white. Its knee is measured
            // in multiples of paper white and never starts above one.
            if (peak < white) peak = white;
            const float knee = rollOff * (peak / white);
            return { true, gamma, white, peak, knee < 1.f ? knee : 1.f };
        }

        constexpr bool NeedsShader() const { return hdr || gamma != 0; }
        constexpr bool operator==(const DisplayTransfer&) const = default;
    };
}
