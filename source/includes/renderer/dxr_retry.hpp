#pragma once

#include <cstdint>

namespace RenderScene
{
    // Only for recoverable import and transfer failures. The host checks
    // device loss and adapter availability separately before each request.
    class DxrRetry
    {
        static constexpr uint32_t StableFrames = 60;
        uint64_t deadline = 0;
        uint32_t delayMs = 2000;
        uint32_t frames = 0;

    public:
        bool Suppressed() const { return deadline != 0; }

        void Failed(uint64_t now)
        {
            deadline = now + delayMs;
            delayMs = delayMs >= 30000 ? 60000 : delayMs * 2;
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
                delayMs = 2000;
                return false;
            }
            if (now < deadline) return false;
            deadline = 0;
            frames = 0;
            return true;
        }
    };
}
