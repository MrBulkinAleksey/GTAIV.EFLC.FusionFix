#pragma once

#include "frame_pacing.hpp"

namespace RenderScene
{
    struct GpuProfileMark
    {
        int section;
        bool begin;
    };

    // Keep counters with the queries that measured these draws. A reset
    // can discard a frame while its query interval still needs closing.
    template<size_t Sections>
    struct GpuProfileFrame
    {
        uint32_t draws[Sections]{};
        uint64_t primitives[Sections]{};
        bool discard{};
    };

    template<size_t Sections>
    struct GpuProfileBlock
    {
        double ms[Sections]{}, draws[Sections]{}, primitives[Sections]{};
        double duration{};
        int samples{};

        // Ticks include both frame boundaries. Only complete frames
        // contribute to any of the three averages.
        bool Add(const GpuProfileFrame<Sections>& frame, uint64_t frequency,
            const uint64_t* ticks, const GpuProfileMark* marks, size_t count)
        {
            if (frame.discard || !frequency || !OrderedGpuTimestamps(ticks,count+2) ||
                ticks[0] == ticks[count+1]) return false;
            const double scale = 1000.0 / double(frequency);
            uint64_t start[Sections]{};
            bool open[Sections]{};
            for (size_t i = 0; i < count; ++i)
            {
                const auto section = marks[i].section;
                if (size_t(section) >= Sections) continue;
                if (marks[i].begin)
                {
                    start[section] = ticks[i+1];
                    open[section] = true;
                }
                else if (open[section])
                {
                    ms[section] += double(ticks[i+1] - start[section]) * scale;
                    open[section] = false;
                }
            }
            for (size_t i = 0; i < Sections; ++i)
            {
                draws[i] += frame.draws[i];
                primitives[i] += double(frame.primitives[i]);
            }
            duration += double(ticks[count+1] - ticks[0]) * scale;
            ++samples;
            return true;
        }
    };
}
