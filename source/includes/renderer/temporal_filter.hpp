#pragma once

#include <algorithm>
#include <array>
#include <cmath>

namespace RenderScene
{
    // Shaders decode raw depth with nearClip * exp2(raw * range).
    inline float ComputeLogDepthRange(float nearClip, float farClip)
    {
        if (!(nearClip > 0.f && farClip > nearClip)) return 0.f;
        const float ratio = farClip / nearClip;
        return std::isfinite(ratio) ? std::log2(ratio) : 0.f;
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
