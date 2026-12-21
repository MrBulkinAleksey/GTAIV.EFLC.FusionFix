#pragma once

#include "retry.hpp"

namespace RenderScene
{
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
