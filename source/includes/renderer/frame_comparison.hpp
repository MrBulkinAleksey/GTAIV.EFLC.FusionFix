#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>

namespace RenderScene
{
    // One BGRA readback with three vertically stacked images. Keep just
    // enough RGB history to identify duplicates, blends and one-frame lag.
    template<size_t Width, size_t Height>
    class FrameComparison
    {
        static constexpr size_t Channels = Width * Height * 3;
        static_assert(Channels && Channels <= UINT32_MAX / 255);
        std::array<uint8_t, Channels> previous{}, older{}, generated{};
        uint32_t lastFrame = 0;
        bool haveFrame = false, havePair = false;

    public:
        struct Sample
        {
            double hudFraction = 0.0, motion = 0.0;
            double toPrevious = 0.0, toCurrent = 0.0, toBlend = 0.0;
            double toOlder = 0.0, olderToPrevious = 0.0, toGenerated = 0.0;
            bool lagAvailable = false;
        };

        void Reset() { haveFrame = havePair = false; }
        bool Consecutive(uint32_t frame) const { return haveFrame && lastFrame + 1u == frame; }

        // A missing interpolation starts a new sequence. The first two
        // images (rendered and pre-HUD) are always present.
        Sample Observe(uint32_t frame, const uint8_t* pixels, size_t pitch, bool interpolated)
        {
            Sample result;
            if (!pixels || pitch < Width * 4)
            {
                Reset();
                return result;
            }
            const bool pair = interpolated && Consecutive(frame);
            const bool lag = pair && havePair;
            uint32_t hud = 0, motion = 0, toPrevious = 0, toCurrent = 0, toBlend = 0;
            uint32_t toOlder = 0, olderToPrevious = 0, toGenerated = 0;
            size_t i = 0;
            for (size_t y = 0; y < Height; ++y)
            {
                const auto* now = pixels + y * pitch;
                const auto* beforeHud = now + Height * pitch;
                const auto* between = pair ? beforeHud + Height * pitch : nullptr;
                for (size_t x = 0; x < Width; ++x)
                {
                    int delta = 0;
                    for (size_t c = x * 4; c < x * 4 + 3; ++c, ++i)
                    {
                        delta += std::abs(now[c] - beforeHud[c]);
                        if (pair)
                        {
                            motion += std::abs(previous[i] - now[c]);
                            toPrevious += std::abs(between[c] - previous[i]);
                            toCurrent += std::abs(between[c] - now[c]);
                            toBlend += std::abs(between[c] - (now[c] + previous[i] + 1) / 2);
                            if (lag)
                            {
                                toOlder += std::abs(between[c] - older[i]);
                                olderToPrevious += std::abs(older[i] - previous[i]);
                                toGenerated += std::abs(between[c] - generated[i]);
                            }
                            older[i] = previous[i];
                            generated[i] = between[c];
                        }
                        previous[i] = now[c];
                    }
                    hud += delta > 12;
                }
            }
            lastFrame = frame;
            haveFrame = true;
            havePair = pair;
            result.hudFraction = double(hud) / (Width * Height);
            result.motion = double(motion) / Channels;
            if (result.motion > 0.5)
            {
                result.toPrevious = double(toPrevious) / motion;
                result.toCurrent = double(toCurrent) / motion;
                result.toBlend = double(toBlend) / motion;
                result.lagAvailable = lag;
                result.toOlder = double(toOlder) / motion;
                result.olderToPrevious = double(olderToPrevious) / motion;
                result.toGenerated = double(toGenerated) / motion;
            }
            return result;
        }
    };
}
