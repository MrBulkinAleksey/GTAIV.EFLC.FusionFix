#pragma once

#include <cstdint>

namespace RenderScene
{
    // The host initializes compact before starting the process. The compiler
    // owns building while alive. The host reads it only after process exit.
    struct TraceStartup
    {
        uint32_t compact;
        volatile uint32_t building;

        bool RetryCompact(uint32_t exitCode, bool alreadyRetried) const
        {
            return !compact && !alreadyRetried && exitCode == 3u && building != 0;
        }
    };
    static_assert(sizeof(TraceStartup) == 8);

    // The marker spans only the synchronous driver call on the worker.
    // Normal failures and C++ exceptions already have an in-process fallback.
    struct TraceBuildScope
    {
        explicit TraceBuildScope(TraceStartup* state) : startup(state)
        {
            if (startup) startup->building = 1u;
        }
        ~TraceBuildScope()
        {
            if (startup) startup->building = 0u;
        }
        TraceBuildScope(const TraceBuildScope&) = delete;
        TraceBuildScope& operator=(const TraceBuildScope&) = delete;
    private:
        TraceStartup* startup;
    };
}
