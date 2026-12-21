#pragma once

#include <cstdint>

namespace RenderScene
{
    // Keep the longer delay across tentative retries until the caller
    // confirms recovery. The clock is monotonic and measured in ms.
    class RetryBackoff
    {
        uint64_t deadline = 0;
        uint32_t delayMs = 2000;

    public:
        bool Pending() const { return deadline != 0; }
        bool Due(uint64_t now) const { return Pending() && now >= deadline; }

        void Failed(uint64_t now)
        {
            deadline = now + delayMs;
            delayMs = delayMs >= 30000 ? 60000 : delayMs * 2;
        }

        void Resume() { deadline = 0; }
        void Reset() { *this = {}; }
    };
}
