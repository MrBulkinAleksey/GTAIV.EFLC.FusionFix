#pragma once

#include "retry.hpp"

namespace RenderScene
{
    // Count confirmed GPU failures separately from transfer retries.
    // A renderer can acknowledge hundreds of frames before the next
    // device hang. Only a quiet interval ends a run of such failures.
    class GpuFailureRecovery
    {
        static constexpr uint64_t QuietMs = 60000;
        uint64_t last = 0, lastDxr = UINT64_MAX;
        uint32_t failures = 0;
        bool exactCounts = false;

        static constexpr bool Recent(uint64_t now, uint64_t previous)
        {
            return now >= previous && now - previous < QuietMs;
        }

    public:
        enum class Action { Restart, RestartWithoutDxr, Stop };

        // The retry window expires, but a working fallback should survive
        // another helper restart without reintroducing padded TLAS builds.
        bool UseExactCounts() const { return exactCounts; }

        Action Failed(uint64_t now, bool withDxr)
        {
            if (!failures || !Recent(now, last))
            {
                failures = 0;
                lastDxr = UINT64_MAX;
            }
            last = now;
            if (failures >= 3) return Action::Stop;
            ++failures;
            if (!withDxr) return Action::Restart;
            const bool repeated = lastDxr != UINT64_MAX && Recent(now, lastDxr);
            exactCounts = true;
            lastDxr = now;
            return repeated ? Action::RestartWithoutDxr : Action::Restart;
        }
    };

    // Only for recoverable import and transfer failures. The host checks
    // device loss and adapter availability separately before each request.
    class DxrRetry
    {
        static constexpr uint32_t StableFrames = 60;
        RetryBackoff retry;
        uint32_t frames = 0;

    public:
        bool Suppressed() const { return retry.Pending(); }

        void Failed(uint64_t now)
        {
            retry.Failed(now);
            frames = 0;
        }

        void Interrupted() { frames = 0; }

        bool Evaluated(uint64_t now, bool withDxr)
        {
            // Ignore an old in-flight DXR result after a copy error, and
            // ordinary upscaling when there is no recovery in progress.
            if (withDxr && Suppressed()) return false;
            if (!withDxr && !Suppressed()) return false;
            if (frames < StableFrames) ++frames;
            if (frames < StableFrames) return false;
            if (withDxr)
            {
                retry.Reset();
                return false;
            }
            if (!retry.Due(now)) return false;
            retry.Resume();
            frames = 0;
            return true;
        }
    };
}
