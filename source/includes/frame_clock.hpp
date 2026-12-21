#pragma once

#include <cstdint>
#include <windows.h>

// The game and helper timestamp the same presentation pipeline. Timing
// diagnostics may be disabled or reloaded while interpolation is active.
namespace Win32FrameClock
{
    inline int64_t Frequency()
    {
        static const int64_t frequency = [] {
            LARGE_INTEGER value{};
            QueryPerformanceFrequency(&value);
            return value.QuadPart;
        }();
        return frequency;
    }

    inline LARGE_INTEGER Now()
    {
        LARGE_INTEGER value{};
        QueryPerformanceCounter(&value);
        return value;
    }

    inline double Milliseconds(int64_t ticks)
    {
        static const double scale = 1000.0 / double(Frequency());
        return double(ticks) * scale;
    }
}
