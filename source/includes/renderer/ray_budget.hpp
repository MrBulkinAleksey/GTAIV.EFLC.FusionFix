#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace RenderScene
{
    // Match the scene controller's 30-sample windows. Drop one stall and one
    // unusually cheap frame, including when some DXR results were unavailable.
    struct TimingWindow
    {
        double sum{}, fastest{}, slowest{};
        unsigned samples{};

        // Validate the timestamp span before normalizing. A sub-millisecond
        // budget can legitimately produce a load ratio above 150.
        bool Add(double ms, float targetMs = 1.f)
        {
            if (!(ms > 0 && ms < 150 && targetMs > 0.f && std::isfinite(targetMs))) return false;
            const double value = ms / targetMs;
            if (!samples || value < fastest) fastest = value;
            if (!samples || value > slowest) slowest = value;
            sum += value;
            ++samples;
            return true;
        }

        double Trimmed() const
        {
            return samples > 2 ? (sum - fastest - slowest) / (samples - 2) : 0;
        }
    };

    // Helper-side quality control. The host can adjust its target while
    // earlier submissions are still in flight, so trim the per-frame ratios.
    struct RayPressure
    {
        TimingWindow load{};
        float value = 0.f;
        float targetMs = 0.f;
        uint32_t generation = 0;

        // A resize can coincide with a change of target. Preserve learned
        // quality, but keep pending timings from entering the new window,
        // even if the previous extent returns before readback.
        void BeginFrame(float requestedMs, bool sceneChanged, bool continuous)
        {
            const bool restart = sceneChanged || (requestedMs > 0) != (targetMs > 0);
            if (restart) value = 0.f;
            if (restart || !continuous)
            {
                load = {};
                ++generation;
            }
            targetMs = requestedMs;
        }

        bool RecordSubmission(double ms, float submittedTargetMs, uint32_t submittedGeneration)
        {
            return generation == submittedGeneration && targetMs > 0 && Record(ms, submittedTargetMs);
        }

        bool Record(double ms, float submittedTargetMs)
        {
            if (!load.Add(ms, submittedTargetMs)) return false;
            if (load.samples == 30)
            {
                const double ratio = load.Trimmed();
                const float step = ratio > 1.08 ? 0.125f : ratio < 0.78 ? -0.125f : ratio < 0.92 ? -0.0625f : 0.f;
                value = std::clamp(value + step, 0.f, 1.f);
                load = {};
            }
            return true;
        }
    };

    struct RayBudget
    {
        float targetMs = 3.f;
        double smoothedLoad{};
        TimingWindow gpu{};

        void ClearWindow()
        {
            gpu = {};
            smoothedLoad = 0;
        }

        void Reset(int fps)
        {
            ClearWindow();
            targetMs = fps > 0 ? std::clamp(600.f / fps, 3.f, 12.f) : 3.f;
        }

        void Update(int fps, double sceneMs, bool mayRecover)
        {
            const double cost = gpu.samples >= 15 ? gpu.Trimmed() : 0;
            gpu = {};
            if (fps <= 0) { Reset(0); return; }
            const double frameMs = 1000.0 / fps;
            const double load = sceneMs / frameMs;
            smoothedLoad = smoothedLoad ? smoothedLoad + (load - smoothedLoad) *
                (load > smoothedLoad ? 0.6 : 0.35) : load;

            const bool over = load > 1.30 || (load > 1.04 && smoothedLoad > 1.04);
            const float previous = targetMs;
            if (load > 1.30)
                targetMs -= 1.25f;
            else if (over)
                targetMs -= float(std::clamp((smoothedLoad - 1.02) * frameMs * 0.35, 0.15, 0.8));
            else if (mayRecover && load < 0.89 && smoothedLoad < 0.89)
                targetMs += float(std::clamp((0.9 - smoothedLoad) * frameMs * 0.2, 0.125, 0.5));
            else if (mayRecover && load < 0.96 && smoothedLoad < 0.96 && targetMs < cost * 1.1)
                targetMs += 0.125f;

            // The helper increases pressure above cost/target = 1.08. Allow
            // that while overloaded, then return to its dead band when stable.
            // Limit changes from delayed measurements after a camera cut.
            const float floorMs = (std::min)(previous + 0.5f, float(cost * (over ? 0.90 : 0.96)));
            targetMs = std::clamp((std::max)(targetMs, floorMs), 3.f, (std::max)(3.f, 850.f / fps));
        }
    };
}
