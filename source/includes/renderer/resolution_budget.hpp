#pragma once

#include <algorithm>
#include <cstdint>

namespace RenderScene
{
    // One quality step per completed timing window. The resolution ceiling
    // is a fraction of the largest input the current upscaler can consume.
    struct ResolutionBudget
    {
        float minimum = 0.7f, limit = 1.f;
        float scale = 1.f, effectPressure = 0.f;

        // The learned fraction is relative to one maximum input grid.
        // Keep the configured bounds across a device or quality reset.
        void Reset()
        {
            scale = limit;
            effectPressure = 0.f;
        }

        void Configure(float lower, float upper, bool keepQuality)
        {
            const float ceiling = std::clamp(upper, 0.5f, 1.f);
            const float floorScale = std::clamp(lower, 0.5f, ceiling);
            const bool changed = minimum != floorScale || limit != ceiling;
            minimum = floorScale;
            limit = ceiling;
            if (!keepQuality || changed) Reset();
        }

        void Update(double load, bool effects, bool dynamic, bool canResize)
        {
            if (load > 1.08)
            {
                if (effects && effectPressure < 1.f)
                    effectPressure += 0.25f;
                else if (dynamic && canResize)
                    scale = (std::max)(minimum, scale - 0.05f);
            }
            else if (load < 0.82)
            {
                // Restore resolution first. A pending retirement fence can
                // temporarily prevent that step without making effects cheaper.
                if (dynamic && scale < limit)
                {
                    if (canResize) scale = (std::min)(limit, scale + 0.05f);
                }
                else if (effects && effectPressure > 0.f)
                    effectPressure -= 0.25f;
            }
        }

        // A disabled controller may still have reduced targets until the
        // previous resize retires. Keep the existing maximum-size inputs
        // until the renderer has actually switched back to the full extent.
        static constexpr bool NeedsDynamicInputs(bool requested, uint32_t width, uint32_t height,
                                                 uint32_t maxWidth, uint32_t maxHeight)
        {
            return requested || width < maxWidth || height < maxHeight;
        }
    };
}
