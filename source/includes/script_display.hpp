#pragma once

#include <cstdint>
#include <utility>

namespace GtaIV::ScriptDisplay
{
    // grcTextureReference and grcRenderTargetPC are distinct CE layouts.
    // Always resolve both names before using a device texture.
    struct Target
    {
        uint32_t d3d;
        uint16_t width, height;
    };

    template<class ReadWord, class IsDisplay>
    Target Resolve(uint32_t parameter, ReadWord read, IsDisplay named)
    {
        if (parameter < 0x10000u) return {};
        const auto ref = read(parameter);
        if (ref < 0x10000u || ref > 0xffffffdfu || !named(read(ref+0x14))) return {};
        const auto target = read(ref+0x18);
        if (target < 0x10000u || target > 0xffffffbfu || !named(read(target+0x30))) return {};
        const auto d3d = read(target+0x34);
        const auto size = read(target+0x3c);
        const auto width = uint16_t(size), height = uint16_t(size>>16);
        if (d3d < 0x10000u || width < 4 || width > 512 || height < 4 || height > 512) return {};
        return {d3d,width,height};
    }

    struct Visibility
    {
        uint32_t lastBody = 0, lastScreen = 0;
        uint8_t misses = 0;
        bool confirmed = false;
        void Observe(uint32_t frame, bool screen)
        {
            if (screen)
            {
                lastScreen = frame;
                confirmed = true;
                misses = 0;
            }
            else if (confirmed && frame != lastScreen && frame != lastBody)
            {
                lastBody = frame;
                if (misses < 2) ++misses;
            }
        }
        // Only a previously confirmed screen can disappear. Allow a single
        // missed draw and keep the last state when the whole prop is culled.
        bool Hidden() const
        {
            return misses >= 2;
        }
    };

    inline void ConvertRow(uint8_t* bgra, uint32_t width)
    {
        for (uint32_t i=0;i<width;++i, bgra+=4)
        {
            std::swap(bgra[0],bgra[2]);
            bgra[3]=255;
        }
    }
}
