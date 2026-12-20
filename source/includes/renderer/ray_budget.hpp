#pragma once

#include <algorithm>

namespace RenderScene
{
    // Match the scene controller's 30-sample windows. Drop one stall and one
    // unusually cheap frame, including when some DXR results were unavailable.
    struct TimingWindow
    {
        double sum{}, fastest{}, slowest{};
        unsigned samples{};

        void Add(double ms)
        {
            if (!(ms > 0 && ms < 150)) return;
            if (!samples || ms < fastest) fastest = ms;
            if (!samples || ms > slowest) slowest = ms;
            sum += ms;
            ++samples;
        }

        double Trimmed() const
        {
            return samples > 2 ? (sum - fastest - slowest) / (samples - 2) : 0;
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
