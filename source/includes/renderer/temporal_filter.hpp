#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace RenderScene
{
    struct RenderDimensions
    {
        uint32_t width = 0;
        uint32_t height = 0;

        constexpr bool Contains(uint32_t w, uint32_t h) const
        {
            return w && h && w <= width && h <= height;
        }

        // Omitted output dimensions select the context size. Only FSR
        // forwards a smaller active output rectangle to the SDK.
        constexpr bool AcceptsOutput(uint32_t w, uint32_t h, bool allowSubrect) const
        {
            if (!w && !h) return width && height;
            return Contains(w, h) && (allowSubrect || (width == w && height == h));
        }
    };

    // Delayed GPU queries and half-rate maps can outlive both camera
    // matrices. A result from the first view after a cut is still valid.
    struct CameraHistory
    {
        uint32_t frame = 0, length = 0;

        constexpr void Advance(uint32_t current, bool valid, bool cut)
        {
            if (!valid || cut || current != frame + 1u) length = 0;
            if (valid && length != UINT32_MAX) ++length;
            frame = current;
        }

        // The host reserves stamp zero for missing inputs. Subtraction
        // also covers a valid capture from before the counter wrapped.
        constexpr uint32_t AgePlusOne(uint32_t capture, uint32_t maxAge) const
        {
            const uint32_t age = frame - capture;
            return capture && age < length && age <= maxAge ? age + 1u : 0u;
        }
    };

    // Normalized world-space camera axes for cut detection and interpolation.
    // The host chooses the forward sign when sending the basis to its SDK.
    struct CameraBasis
    {
        float axes[3][3]{};

        bool FromRows(const double (&world)[4][4])
        {
            for (int i = 0; i < 3; ++i)
            {
                const auto& row = world[i];
                const double squared = row[0]*row[0] + row[1]*row[1] + row[2]*row[2];
                if (!(squared > 0.0) || !std::isfinite(squared)) return false;
                const double scale = 1.0 / std::sqrt(squared);
                for (int j = 0; j < 3; ++j)
                    axes[i][j] = float(row[j] * scale);
            }
            return true;
        }

        bool RotationCut(const CameraBasis& previous) const
        {
            // The trace of the relative rotation is 1 + 2*cos(angle).
            // A turn beyond 60 degrees breaks history, including pure roll.
            double trace = 0.0;
            for (int i = 0; i < 3; ++i)
                for (int j = 0; j < 3; ++j)
                    trace += double(axes[i][j]) * previous.axes[i][j];
            return trace < 2.0;
        }
    };

    // Eight phases per output pixel area covered by a render pixel.
    // Square the integer extents before dividing so exact phase boundaries
    // agree between the game camera and standalone upscaler hosts.
    inline uint32_t JitterPhaseCount(uint32_t renderWidth, uint32_t displayWidth)
    {
        if (!renderWidth || displayWidth <= renderWidth) return 8u;
        const double phases = std::ceil((8.0 * displayWidth * displayWidth) / (double(renderWidth) * renderWidth));
        return phases >= double(UINT32_MAX) ? UINT32_MAX : static_cast<uint32_t>(phases);
    }

    struct JitterSample
    {
        float x = 0.f;
        float y = 0.f;
    };

    constexpr float HaltonSequence(uint32_t index, uint32_t base)
    {
        if (base < 2u) return 0.f;
        float factor = 1.f, value = 0.f;
        while (index)
        {
            factor /= float(base);
            value += factor * float(index % base);
            index /= base;
        }
        return value;
    }

    constexpr JitterSample HaltonOffset(uint32_t index)
    {
        return { HaltonSequence(index, 2u) - 0.5f, HaltonSequence(index, 3u) - 0.5f };
    }

    // Index zero is the corner of the pixel. Start each cycle at one.
    // Keep host phase counts independent of the common precomputed range.
    inline constexpr auto JitterOffsets = []
    {
        std::array<JitterSample, 128> offsets{};
        for (uint32_t i = 0; i < offsets.size(); ++i)
            offsets[i] = HaltonOffset(i + 1u);
        return offsets;
    }();

    constexpr JitterSample TemporalJitter(uint32_t frame, uint32_t phases)
    {
        if (!phases) return {};
        const auto phase = frame % phases;
        return phase < JitterOffsets.size() ? JitterOffsets[phase] : HaltonOffset(phase + 1u);
    }

    // Shaders decode raw depth with nearClip * exp2(raw * range).
    inline float ComputeLogDepthRange(float nearClip, float farClip)
    {
        if (!(nearClip > 0.f && farClip > nearClip)) return 0.f;
        const float ratio = farClip / nearClip;
        return std::isfinite(ratio) ? std::log2(ratio) : 0.f;
    }

    // Fold the unjittered perspective ray into the current-view to
    // previous-clip transform. Row-vector input is (ndc.x, ndc.y, 1,
    // near / viewDepth). A clear pixel has zero translation weight.
    inline void PrepareCameraReprojection(double (&toPrevious)[4][4], const double (&projection)[4][4], double nearClip)
    {
        for (int i = 0; i < 4; ++i)
        {
            toPrevious[0][i] /= projection[0][0];
            toPrevious[1][i] /= projection[1][1];
            toPrevious[2][i] = projection[2][0] * toPrevious[0][i] +
                               projection[2][1] * toPrevious[1][i] - toPrevious[2][i];
            toPrevious[3][i] /= nearClip;
        }
    }

    // Both cameras are valid when history is available. Re-encode the
    // same view distance before clamping it to the current neighbourhood.
    struct LogDepthTransform
    {
        float scale = 1.f, bias = 0.f;
    };

    inline LogDepthTransform LogDepthHistory(float previousNear, float previousRange, float currentNear, float currentRange)
    {
        const float shift = previousNear == currentNear ? 0.f :
            float(std::log2(double(previousNear) / currentNear) / currentRange);
        return {previousRange / currentRange, shift};
    }

    // Local TAA only raises the current weight. The difference between
    // two tonemapped luminances is at most one before scaling.
    constexpr bool TemporalMaskCanRaiseWeight(float minimum, float scale, float maximum)
    {
        return std::min(scale, 1.0f) * maximum > minimum;
    }

    // One axis of the 3x3 Gaussian reconstruction kernel. Subtract the
    // nearest tap's squared distance before exponentiating. The common
    // jitter squared term cancels, and one weight is always exactly one.
    inline std::array<float, 3> TemporalWeights(float jitter)
    {
        if (!std::isfinite(jitter)) return {0.f, 1.f, 0.f};
        const double offset = 2.0 * jitter;
        const double shift = (std::max)(std::abs(offset) - 1.0, 0.0);
        const double left = std::exp(-2.29 * (1.0 + offset + shift));
        const double middle = std::exp(-2.29 * shift);
        const double right = std::exp(-2.29 * (1.0 - offset + shift));
        const double sum = left + middle + right;
        return {float(left / sum), float(middle / sum), float(right / sum)};
    }
}
