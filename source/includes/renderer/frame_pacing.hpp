#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace RenderScene
{
    // A cut seeds the clock with the current rendered frame. The first
    // usable interval after a gap must not contain any time spent paused.
    struct PresentationCadence
    {
        int64_t last = 0;
        double milliseconds = 0.0;

        void Advance(int64_t now, int64_t frequency, bool reset = false)
        {
            const double elapsed = !reset && last > 0 && now > last && frequency > 0 ?
                double(now - last) * 1000.0 / double(frequency) : 0.0;
            last = now;
            if (!(elapsed > 0.0 && elapsed < 250.0)) milliseconds = 0.0;
            else if (milliseconds > 0.0) milliseconds += (elapsed - milliseconds) * 0.1;
            else milliseconds = elapsed;
        }
    };

    // One completed, non-disjoint frame. Timestamps on the same command
    // stream are ordered. Read only the brackets of the desired fractions
    // and share any common checkpoints between the two presents.
    template<size_t Capacity>
    struct FrameTimeline
    {
        std::array<uint64_t, Capacity> times{};
        std::array<bool, Capacity> known{};

        template<class Read>
        bool DrawAt(const std::array<uint32_t, Capacity>& draws, size_t count, double fraction, Read&& read, double& draw)
        {
            if (count < 3 || count > Capacity || !(fraction >= 0.0 && fraction <= 1.0)) return false;
            auto fetch = [&](size_t i)
            {
                if (!known[i]) known[i] = read(i, times[i]);
                return known[i];
            };
            size_t lo = 0, hi = count - 1;
            if (!fetch(hi) || !fetch(lo) || times[hi] <= times[lo]) return false;
            const double aim = fraction * static_cast<double>(times[hi] - times[lo]);
            while (hi - lo > 1)
            {
                const size_t mid = (lo + hi) / 2;
                if (!fetch(mid) || times[mid] < times[lo] || times[mid] > times[hi] ||
                    draws[mid] < draws[lo] || draws[mid] > draws[hi]) return false;
                // The first timestamp at the aim wins, including ties.
                if (static_cast<double>(times[mid] - times[0]) < aim) lo = mid;
                else hi = mid;
            }
            const double start = static_cast<double>(times[lo] - times[0]);
            const double span = static_cast<double>(times[hi] - times[lo]);
            const double part = span > 0.0 ? (aim - start) / span : 0.0;
            draw = draws[lo] + part * (draws[hi] - draws[lo]);
            return true;
        }
    };
}
