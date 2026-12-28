#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

namespace RenderScene
{
    // A quarter second breaks continuity. A pair checked on the same
    // tick is fresh, even though it cannot yield an interval for pacing.
    // Compare integer deltas first, including clocks not divisible by four.
    constexpr bool FrameExpired(int64_t start, int64_t now, int64_t frequency)
    {
        return start <= 0 || now < start || frequency <= 0 || now - start > (frequency - 1) / 4;
    }

    inline double FrameIntervalMs(int64_t start, int64_t now, int64_t frequency)
    {
        if (FrameExpired(start, now, frequency)) return 0.0;
        return double(now - start) * 1000.0 / double(frequency);
    }

    // The draw hook observes integer counts. Round the prediction up once
    // per pair to preserve the first draw at or beyond the fractional aim.
    // Zero retains the clock fallback until a positive estimate is available.
    constexpr uint32_t PresentationDraw(double prediction, double average, double fraction)
    {
        const double target = prediction > 0.0 ? prediction : average * fraction;
        if (!(target > 0.0)) return 0;
        if (target >= UINT32_MAX) return UINT32_MAX;
        const auto whole = static_cast<uint32_t>(target);
        return whole + (target > whole);
    }

    // A previous GPU timeline predicts a draw, not a time. Let that draw
    // absorb up to a fifth of the interval for the copy and Present. Once
    // the clock reaches the target, a shorter draw list must not block it.
    struct PresentationWindow
    {
        int64_t earliest = 0, target = 0;

        constexpr void Schedule(int64_t start, int64_t interval)
        {
            target = start + interval;
            earliest = target - interval / 5;
        }

        constexpr bool Due(int64_t now, bool predictedDraw) const
        {
            return now >= (predictedDraw ? earliest : target);
        }

        // The helper submission can already have spent the first interval.
        // Check the first draw, then sample periodically during geometry.
        constexpr bool CheckDraw(uint32_t draw, bool predicted, bool postProcessing) const
        {
            return predicted || postProcessing || draw == 1 || (draw & 15u) == 0 || earliest == target;
        }
    };

    // A long section without draws has no intermediate presentation
    // slots. Track its position in GPU time, independent of clock units.
    struct DrawFreeInterval
    {
        double begin = 0.0, end = 0.0;

        bool Observe(uint64_t first, uint64_t before, uint64_t after, uint64_t last)
        {
            if (first > before || before > after || after > last || first == last) return false;
            const double scale = 1.0 / static_cast<double>(last - first);
            const double weight = end > begin ? 0.25 : 1.0;
            begin += (static_cast<double>(before - first) * scale - begin) * weight;
            end += (static_cast<double>(after - first) * scale - end) * weight;
            return true;
        }

        // Use opposite edges only if they are the closer choices for
        // the two targets and the gap covers the normal early tolerance.
        // Clipping the draw prediction near frame end must not shorten
        // the delay that starts at the actual generated Present.
        bool CanSplitPair(double generated, double delay) const
        {
            const double middle = (begin + end) * 0.5;
            return delay > 0.0 && generated <= middle && middle <= generated + delay &&
                end - begin >= delay * 0.8;
        }

        // The near edge can be the last chance to show the generated
        // image even when the far edge is too early for the real one.
        // Leave the ordinary clock and draw checks active in that case.
        bool ReachesRenderedWindow(double generated, double delay) const
        {
            return end >= generated + delay * 0.8;
        }
    };

    // A cancelled job keeps an acquired slot for the next Present.
    // A timeout can recover on the next job, a broken wait object can
    // only be replaced when the swap chain is recreated.
    enum class LatencySlot { Waiting, Acquired, Unavailable };

    constexpr LatencySlot AfterLatencyWait(bool signalled, bool timeout)
    {
        return signalled ? LatencySlot::Acquired : timeout ? LatencySlot::Waiting : LatencySlot::Unavailable;
    }

    // If the latency wait did not signal, spend the prepared allocator
    // on the rendered frame. Never wait twice for the same stalled pair.
    enum class PairAction { RenderOnly, Interpolate, Expired, LatencyMiss };

    constexpr PairAction PlanPair(bool interpolate, bool latencyMiss, bool expired)
    {
        if (!interpolate) return PairAction::RenderOnly;
        if (expired) return PairAction::Expired;
        return latencyMiss ? PairAction::LatencyMiss : PairAction::Interpolate;
    }

    // A status-only Present has no visible partner to space. A blocking
    // flip can also exhaust the pair's lifetime before the copy fence wait.
    constexpr bool CanPaceAfterFlip(int64_t pairStart, int64_t presented, int64_t returned, int64_t frequency)
    {
        return presented >= pairStart && returned >= presented && !FrameExpired(pairStart,returned,frequency);
    }

    // Count a blocking Present towards the CPU gap when its copy has
    // already completed on return. If the copy was still pending, start
    // spacing at completion so queued GPU work cannot bunch both flips.
    inline double RemainingPresentationDelay(double targetMs, int64_t pairStart, int64_t generated, int64_t lateCopy,
        int64_t acquired, int64_t frequency)
    {
        const auto origin = lateCopy ? lateCopy : generated;
        if (!(targetMs > 0.0) || generated < pairStart || origin < generated || acquired < origin ||
            FrameExpired(pairStart, acquired, frequency)) return 0.0;
        const double left = targetMs - FrameIntervalMs(origin, acquired, frequency);
        if (left <= 0.0) return 0.0;
        const double budget = 250.0 - FrameIntervalMs(pairStart, acquired, frequency);
        return left < budget ? left : budget;
    }

    // Hosts that supply elapsed milliseconds directly have the same
    // quarter-second continuity limit as the integer clock above.
    struct TemporalTiming
    {
        float milliseconds;
        bool reset;
    };

    constexpr TemporalTiming ResolveTemporalTiming(float elapsedMs, bool cut)
    {
        if (!(elapsedMs > 0.f && elapsedMs < 250.f)) return {1000.f / 60.f, true};
        return {elapsedMs, cut};
    }

    // A cut seeds the clock with the current rendered frame. The first
    // usable interval after a gap must not contain any time spent paused.
    struct PresentationCadence
    {
        int64_t last = 0;
        double milliseconds = 0.0;
        double older = 0.0, previous = 0.0;

        void Advance(int64_t now, int64_t frequency, bool reset = false)
        {
            const double elapsed = reset ? 0.0 : FrameIntervalMs(last, now, frequency);
            last = now;
            if (!elapsed)
            {
                older = previous = milliseconds = 0.0;
                return;
            }
            if (!milliseconds) milliseconds = elapsed;
            else
            {
                // One long upload should not stretch the following ten
                // pairs. Two consecutive samples can confirm a new rate.
                double target = elapsed, gain = 0.1;
                if (older > 0.0)
                {
                    const double lo = previous < older ? previous : older;
                    const double hi = previous > older ? previous : older;
                    target = elapsed < lo ? lo : elapsed > hi ? hi : elapsed;
                    if ((elapsed > 1.25*milliseconds && previous > 1.25*milliseconds) ||
                        (elapsed < 0.8*milliseconds && previous < 0.8*milliseconds)) gain = 0.5;
                }
                milliseconds += (target - milliseconds) * gain;
            }
            older = previous;
            previous = elapsed;
        }

        // A rendered-only job may have no Evaluate timestamp. Its arrival
        // still bounds the queue wait and the time inside Present.
        void FinishFlip(int64_t pairStart, int64_t presented, int64_t returned, int64_t frequency)
        {
            if (!CanPaceAfterFlip(pairStart ? pairStart : last,presented,returned,frequency))
                *this = {};
        }
    };

    // The provider owns both flips. Observe one Evaluate per pair and
    // adjust its variance compensation only for recurring changes in rate.
    struct SwapChainCadence
    {
        int64_t last = 0;
        double previous = 0.0;
        uint32_t samples = 0, jumps = 0, quiet = 0;
        bool variable = false;
        int64_t displayTicks = 0;
        double previousWork = 0.0;

        // Both waits happen on the Evaluate thread on this path. Charge
        // them to the interval that ends at the *next* Evaluate arrival.
        void FinishPair(int64_t acquire, int64_t acquired, int64_t present, int64_t returned)
        {
            if (last > 0 && last <= acquire && acquire <= acquired && acquired <= present && present <= returned)
                displayTicks = (acquired-acquire) + (returned-present);
            else *this = {};
        }

        bool Advance(int64_t start, int64_t frequency, bool reset)
        {
            const double elapsed = reset ? 0.0 : FrameIntervalMs(last,start,frequency);
            if (!elapsed)
            {
                *this = {};
                last = start;
                return false;
            }
            const double work = displayTicks < start-last ?
                elapsed - double(displayTicks)*1000.0/double(frequency) : elapsed;
            displayTicks = 0;
            last = start;
            if (previous > 0.0)
            {
                const double shorter = previous < elapsed ? previous : elapsed;
                const double longer = previous > elapsed ? previous : elapsed;
                // Don't amplify the provider's own back-pressure. Only
                // count changes also visible outside the display waits.
                const double drift = work > previousWork ? work-previousWork : previousWork-work;
                if (longer-shorter > 2.0 && longer > 1.25*shorter && drift > 2.0 &&
                    drift >= 0.5*(longer-shorter)) ++jumps;
                if (++samples == 12)
                {
                    if (jumps >= 4) variable = true;
                    quiet = jumps <= 1 ? quiet+1 : 0;
                    if (quiet >= 2) variable = false;
                    samples = jumps = 0;
                }
            }
            previous = elapsed;
            previousWork = work;
            return variable;
        }
    };

    // Partition a visible Present-to-Present interval on the synchronous
    // provider path. These CPU boundaries never imply scan-out timestamps.
    struct DisplayBreakdown
    {
        uint32_t samples = 0, slow = 0;
        std::array<uint32_t,5> longest{};
        std::array<double,5> peak{};
        double peakMs = 0.0;

        void Record(int64_t previous, int64_t returned, int64_t evaluate, int64_t prepared,
            int64_t acquire, int64_t acquired, int64_t present, int64_t frequency)
        {
            const double ms = FrameIntervalMs(previous,present,frequency);
            if (!ms || returned < previous || evaluate < returned || prepared < evaluate ||
                acquire < prepared || acquired < acquire || present < acquired) return;
            ++samples;
            if (ms < 50.0) return;
            ++slow;
            const std::array<int64_t,5> ticks{returned-previous, evaluate-returned, prepared-evaluate,
                acquire-prepared + (present-acquired), acquired-acquire};
            ++longest[std::max_element(ticks.begin(),ticks.end()) - ticks.begin()];
            if (ms <= peakMs) return;
            peakMs = ms;
            for (size_t i=0; i<ticks.size(); ++i) peak[i] = double(ticks[i])*1000.0/double(frequency);
        }
    };

    // Measure rendered Present calls independently of the interpolation
    // clock. A cut resets pacing but does not stop rendered frames arriving.
    struct PresentationIntervals
    {
        int64_t last = 0;
        uint32_t visibility = 0;
        uint32_t samples = 0, gaps = 0;
        double totalMs = 0.0, peakMs = 0.0;
        double previousMs = 0.0, differences = 0.0;
        uint32_t pairs = 0, jumps = 0, over50 = 0, over100 = 0;
        std::array<float,300> durations{};

        void Record(int64_t now, int64_t frequency, uint32_t window, bool rendered = true)
        {
            // A visible generated flip is between samples. A hidden one
            // breaks continuity even if its rendered partner is visible.
            if (!rendered && now) return;
            if (last)
            {
                const double elapsed = window == visibility ? FrameIntervalMs(last,now,frequency) : 0.0;
                if (elapsed > 0.0)
                {
                    if (previousMs > 0.0)
                    {
                        const double change = elapsed > previousMs ? elapsed-previousMs : previousMs-elapsed;
                        differences += change;
                        ++pairs;
                        jumps += change > 10.0;
                    }
                    over50 += elapsed >= 50.0;
                    over100 += elapsed >= 100.0;
                    if (samples < durations.size()) durations[samples] = float(elapsed);
                    ++samples;
                    totalMs += elapsed;
                    if (elapsed > peakMs) peakMs = elapsed;
                }
                else ++gaps;
                previousMs = elapsed;
            }
            last = now;
            visibility = window;
        }

        double MeanMs() const { return samples ? totalMs / samples : 0.0; }

        struct Tail { float p95, p99; };
        Tail Percentiles() const
        {
            if (!samples) return {};
            auto sorted = durations;
            const auto count = (std::min)(size_t(samples),sorted.size());
            std::sort(sorted.begin(),sorted.begin()+count);
            return {sorted[(95*count-1)/100],sorted[(99*count-1)/100]};
        }

        // Preserve both the interval and the comparison across reports.
        PresentationIntervals NextReport() const
        {
            PresentationIntervals next{last,visibility};
            next.previousMs = previousMs;
            return next;
        }
    };

    // Opposite errors cancel in the mean gap. Compare every pair with
    // its own scheduled interval before aggregating CPU or GPU samples.
    struct PresentationError
    {
        double targetMs = 0.0, absoluteMs = 0.0, peakMs = 0.0;

        void Record(double gap, double target)
        {
            const double error = gap < target ? target - gap : gap - target;
            targetMs += target;
            absoluteMs += error;
            if (error > peakMs) peakMs = error;
        }
    };

    // Measure both sides of the same visible generated flip. Alternating
    // short and long gaps can have equal means even with severe judder.
    struct PresentationBalance
    {
        uint32_t samples = 0;
        double firstMs = 0.0, secondMs = 0.0, firstPeakMs = 0.0;
        double differenceMs = 0.0, peakDifferenceMs = 0.0;

        void Record(int64_t previous, int64_t generated, int64_t rendered, int64_t frequency)
        {
            if (generated < previous || rendered < generated || rendered == previous ||
                FrameExpired(previous,rendered,frequency)) return;
            // Same-tick flips on one side are meaningful. Subtract the
            // integer clock values before converting to milliseconds.
            const double first = FrameIntervalMs(previous,generated,frequency);
            const double second = FrameIntervalMs(generated,rendered,frequency);
            const double difference = first > second ? first - second : second - first;
            ++samples;
            firstMs += first;
            secondMs += second;
            if (first > firstPeakMs) firstPeakMs = first;
            differenceMs += difference;
            if (difference > peakDifferenceMs) peakDifferenceMs = difference;
        }
    };

    // Both markers must belong to one non-disjoint GPU recording. Keep
    // delayed pairs in the overall mean and expose their contribution.
    struct GpuPresentationGaps
    {
        uint32_t samples = 0, late = 0;
        double totalMs = 0.0, minimumMs = 0.0, maximumMs = 0.0, lateMs = 0.0;
        PresentationError error;
        double generatedFractionSum = 0.0;
        PresentationError generatedError;

        void Record(uint64_t first, uint64_t generated, uint64_t rendered, uint64_t last,
            uint64_t frequency, bool atEnd, double targetMs, double generatedAim)
        {
            if (!frequency || first > generated || generated > rendered || rendered > last || first == last) return;
            // A well-spaced pair can still start late. Compare the first
            // marker with its aim on this recording's own GPU timeline.
            const double frameMs = double(last - first) * 1000.0 / double(frequency);
            generatedFractionSum += double(generated - first) / double(last - first);
            generatedError.Record(double(generated - first) * 1000.0 / double(frequency), frameMs * generatedAim);
            const double gap = double(rendered - generated) * 1000.0 / double(frequency);
            if (!samples || gap < minimumMs) minimumMs = gap;
            if (!samples || gap > maximumMs) maximumMs = gap;
            ++samples;
            totalMs += gap;
            error.Record(gap,targetMs);
            if (atEnd)
            {
                ++late;
                lateMs += gap;
            }
        }
    };

    enum class PresentOutcome { Shown, Expired, RetryAtEnd, Failed, DeviceLost };

    // A failed copy can still leave usable targets for sharpening. A lost
    // device cannot. Both retry on the same clock unless reset happens first.
    struct PresentationRetry
    {
        uint64_t after = 0;
        bool deviceLost = false;

        constexpr void Defer(uint64_t now, PresentOutcome outcome = PresentOutcome::Failed)
        {
            after = now + 2000;
            deviceLost = outcome == PresentOutcome::DeviceLost;
        }

        constexpr bool Waiting(uint64_t now)
        {
            if (now < after) return true;
            *this = {};
            return false;
        }
    };

    // A deferred pair has one slot per draw. At the final boundary only
    // the real image still has a useful display interval. Select it before
    // acquiring the generated texture, including after a refused draw.
    class PendingPresentation
    {
        enum class Image { None, Generated, AtGamePresent, Rendered };
        Image next = Image::None;

    public:
        void Begin(bool deferred) { next = deferred ? Image::Generated : Image::AtGamePresent; }
        explicit operator bool() const { return next != Image::None; }
        bool Generated() const { return next == Image::Generated; }

        // In immediate mode the generated image is already in the back
        // buffer. Device Present can also invoke the swap chain hook.
        bool ObserveGamePresent()
        {
            if (next != Image::AtGamePresent) return false;
            next = Image::Rendered;
            return true;
        }

        bool SkipGenerated()
        {
            if (!Generated()) return false;
            next = Image::Rendered;
            return true;
        }

        void Finish(PresentOutcome outcome)
        {
            // After a refused draw the generated transfer has already
            // been consumed. Its target can now preserve the HUD mask.
            if (outcome == PresentOutcome::RetryAtEnd)
            {
                if (next != Image::None) next = Image::Rendered;
            }
            else
                next = outcome == PresentOutcome::Shown && Generated() ? Image::Rendered : Image::None;
        }
    };

    // Frame zero may start a new sequence. Never interpolate across a wrap.
    constexpr bool ConsecutiveFrames(uint64_t previous, uint64_t current)
    {
        return current != 0 && current == previous + 1;
    }

    // A swap chain may accept the configuration but skip the dispatch.
    // Only an actual SDK dispatch can supply history for the next pair.
    enum class GenerationDispatch { Skipped, Failed, Reset, Interpolated };

    // A generation request consumes one preparation, including on an ID
    // mismatch. Keep the last attempted ID for gap diagnostics. Hosts can
    // start at frame zero, so an ID alone cannot indicate readiness.
    struct FramePreparation
    {
        uint64_t frameId = 0;
        bool ready = false;
        bool reset = false;
        bool generated = false;

        void Begin(uint64_t id, bool cut)
        {
            reset = cut || !generated || !ConsecutiveFrames(frameId, id);
            frameId = id;
            ready = generated = false;
        }

        bool Consume(uint64_t id, bool lateCut = false)
        {
            const bool match = ready && frameId == id;
            ready = generated = false;
            if (match && lateCut) reset = true;
            return match;
        }

        // A matched request can still stall on the command allocator.
        // Report a new cut once, preserving any earlier reset.
        bool ExpireBeforeDispatch(int64_t pairStart, int64_t now, int64_t frequency)
        {
            if (reset || !FrameExpired(pairStart, now, frequency)) return false;
            reset = true;
            return true;
        }

        // Only a successful generation supplies the next frame's history.
        // Call with false also when the host only presents the real frame.
        void Finish(bool accepted)
        {
            ready = false;
            generated = accepted;
        }

        void Finish(GenerationDispatch dispatch)
        {
            if (dispatch == GenerationDispatch::Reset) reset = true;
            Finish(dispatch == GenerationDispatch::Reset || dispatch == GenerationDispatch::Interpolated);
        }

        bool Interpolated() const { return generated && !reset; }
    };

    // A skipped GPU stage may share its neighbour's timestamp. A backwards
    // step invalidates the whole sample, including the otherwise valid stages.
    constexpr bool OrderedGpuTimestamps(const uint64_t* ticks, size_t count)
    {
        if (count < 2) return false;
        for (size_t i = 1; i < count; ++i)
            if (ticks[i] < ticks[i-1]) return false;
        return true;
    }

    // Query zero starts the frame. Only stages with work append an end
    // timestamp, so a single contiguous resolve covers the whole sequence.
    template<size_t Stages>
    struct GpuStageQueries
    {
        static_assert(Stages > 0 && Stages <= 255);
        uint8_t stages[Stages]{};
        uint32_t count = 0;

        constexpr uint32_t Append(uint32_t stage)
        {
            if (stage >= Stages || count >= Stages) return 0;
            stages[count++] = uint8_t(stage);
            return count;
        }

        bool Accumulate(const uint64_t* ticks, double toMs, double (&sums)[Stages]) const
        {
            if (!OrderedGpuTimestamps(ticks, count + 1)) return false;
            for (uint32_t i = 0; i < count; ++i)
                sums[stages[i]] += double(ticks[i + 1] - ticks[i]) * toMs;
            return true;
        }
    };

    // A second queue may have a different clock and run only a subset
    // of the stages. Keep its samples separate from the frame budget.
    template<size_t Stages>
    struct GpuStageAverages
    {
        double sums[Stages]{};
        uint32_t samples[Stages]{};

        void Record(const GpuStageQueries<Stages>& queries, const uint64_t* ticks, double ticksPerMs)
        {
            if (!(ticksPerMs > 0.0) || !queries.Accumulate(ticks, 1.0 / ticksPerMs, sums)) return;
            for (uint32_t i = 0; i < queries.count; ++i) ++samples[queries.stages[i]];
        }

        double Mean(size_t stage) const { return samples[stage] ? sums[stage] / samples[stage] : 0.0; }
    };

    // A moving budget belongs to the submitted frame, even when it
    // changes before the GPU readback completes.
    struct GpuBudgetWindow
    {
        uint32_t samples = 0, over = 0;
        double targetSum = 0, pressureSum = 0;
        float minTarget = 0, maxTarget = 0;

        constexpr void Record(double elapsed, float target, float pressure)
        {
            if (!(target > 0.f)) return;
            if (!samples || target < minTarget) minTarget = target;
            if (!samples || target > maxTarget) maxTarget = target;
            ++samples;
            over += elapsed > target;
            targetSum += target;
            pressureSum += pressure;
        }

        constexpr double MeanTarget() const { return samples ? targetSum / samples : 0.; }
        constexpr double MeanPressure() const { return samples ? pressureSum / samples : 0.; }
    };

    // Attribute each long CPU interval once, even when individual frame
    // logs are rate limited. These spans include waits and can overlap GPU
    // work. They must not be added to GPU pass timings.
    struct EvaluateHitches
    {
        uint32_t samples = 0, slow = 0, severe = 0;
        std::array<uint32_t,5> longest{};
        int64_t peakTicks = 0;
        uint64_t peakFrame = 0;
        uint32_t peakScene = 0;

        bool Record(uint64_t frame, uint32_t scene, int64_t frequency, const std::array<int64_t,6>& times)
        {
            if (frequency <= 0 || !std::is_sorted(times.begin(),times.end())) return false;
            ++samples;
            const auto elapsed = times.back()-times.front();
            if (elapsed < (frequency+19)/20) return false;
            ++slow;
            severe += elapsed >= (frequency+9)/10;
            size_t stage = 0;
            for (size_t i = 1; i < longest.size(); ++i)
                if (times[i+1]-times[i] > times[stage+1]-times[stage]) stage = i;
            ++longest[stage];
            if (elapsed > peakTicks)
            {
                peakTicks = elapsed;
                peakFrame = frame;
                peakScene = scene;
            }
            return true;
        }
    };

    // Evaluate timestamps end after upscale or optional generation Prepare.
    // The diagnostic end marker is outside this count. The two optional
    // markers split input refinement and shadow motion independently.
    struct EvaluateStages
    {
        static constexpr uint32_t MaxStamps = 6;
        uint32_t inputsReady = 0, upscaled = 0, prepareStart = 0;
        bool prepared = false;

        static constexpr EvaluateStages Decode(uint32_t count, bool splitInputs, bool splitShadow = false)
        {
            const uint32_t ready = splitInputs ? 2u : 1u;
            const uint32_t prepare = ready + 1 + uint32_t(splitShadow);
            const bool prepared = count == prepare + 2;
            if (!prepared && (splitShadow || count != ready + 2)) return {};
            return {ready,ready + 1,prepare,prepared};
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
        bool clockReady = false;

        // The two frame boundaries need at least one interior sample.
        static constexpr bool ValidCount(size_t count) { return count >= 3 && count <= Capacity; }

        // The clock check and the checkpoints retire independently. Keep
        // successful reads until the ring slot starts another frame.
        void Reset()
        {
            clockReady = false;
            known.fill(false);
        }

        template<class Read>
        bool CheckClock(Read&& read)
        {
            if (!clockReady) clockReady = read();
            return clockReady;
        }

        template<class Read>
        bool Fetch(size_t i, Read&& read)
        {
            if (i >= Capacity) return false;
            if (!known[i]) known[i] = read(i, times[i]);
            return known[i];
        }

        template<class Read>
        bool DrawAt(const std::array<uint32_t, Capacity>& draws, size_t count, double fraction, Read&& read, double& draw,
            size_t origin = 0)
        {
            if (!ValidCount(count) || origin >= count - 1 || !(fraction >= 0.0 && fraction <= 1.0)) return false;
            size_t lo = origin, hi = count - 1;
            if (!Fetch(hi, read) || !Fetch(0, read) || times[hi] <= times[0]) return false;
            // Immediate interpolation can finish well after recording starts.
            // Delay by a fraction of the full period from that flip. Bound
            // the search to draws still reachable after the generated image.
            if (origin && (!Fetch(origin, read) || times[origin] < times[0] || times[origin] > times[hi] ||
                draws[origin] < draws[0] || draws[origin] > draws[hi])) return false;
            const double aim = fraction * static_cast<double>(times[hi] - times[0]);
            if (origin && aim > static_cast<double>(times[hi] - times[origin]))
            {
                draw = draws[hi];
                return true;
            }
            while (hi - lo > 1)
            {
                const size_t mid = (lo + hi) / 2;
                if (!Fetch(mid, read) || times[mid] < times[lo] || times[mid] > times[hi] ||
                    draws[mid] < draws[lo] || draws[mid] > draws[hi]) return false;
                // The first timestamp at the aim wins, including ties.
                if (static_cast<double>(times[mid] - times[origin]) < aim) lo = mid;
                else hi = mid;
            }
            const double start = static_cast<double>(times[lo] - times[origin]);
            const double span = static_cast<double>(times[hi] - times[lo]);
            const double part = span > 0.0 ? (aim - start) / span : 0.0;
            // Both sides of a draw-free exchange have the same count N.
            // Hook N runs before the exchange. Its far edge is reachable
            // on N+1, unless this is the final flip with no more draws.
            if (draws[lo] == draws[hi] && draws[hi] < draws[count - 1])
                draw = draws[hi] + (part > 0.5 ? 1.0 : 0.0);
            else
                draw = draws[lo] + part * (draws[hi] - draws[lo]);
            return true;
        }
    };

    // Track actual display refresh timing from presentation feedback
    // (such as DXGI_FRAME_STATISTICS SyncQPCTime / SyncRefreshCount).
    // Distinguishes fixed-refresh displays from VRR over a 64-sample window
    // and snaps manual FrameGen pacing targets to the fixed refresh grid so
    // paced flips do not drift across vblank boundaries.
    struct RefreshGrid
    {
        static constexpr uint32_t Window = 64;
        int64_t lastSyncTime = 0;
        uint32_t lastSyncCount = 0;
        double periodTicks = 0.0;
        int64_t anchorTime = 0;
        uint32_t samples = 0, offGrid = 0;
        bool variable = false;
        bool locked = false;

        void Reset() { *this = {}; }

        void Observe(int64_t syncTime, uint32_t syncCount, int64_t frequency)
        {
            if (syncTime <= 0 || frequency <= 0) return;
            if (lastSyncTime <= 0 || syncTime <= lastSyncTime || syncCount <= lastSyncCount)
            {
                lastSyncTime = syncTime;
                lastSyncCount = syncCount;
                return;
            }
            const uint32_t deltaCount = syncCount - lastSyncCount;
            const int64_t deltaTicks = syncTime - lastSyncTime;
            lastSyncTime = syncTime;
            lastSyncCount = syncCount;
            if (deltaTicks > frequency / 4) return;
            const double samplePeriod = static_cast<double>(deltaTicks) / static_cast<double>(deltaCount);
            const double minPeriod = static_cast<double>(frequency) / 1000.0;
            const double maxPeriod = static_cast<double>(frequency) / 20.0;
            if (samplePeriod < minPeriod || samplePeriod > maxPeriod) return;

            if (!locked)
            {
                periodTicks = periodTicks > 0.0 ? periodTicks + (samplePeriod - periodTicks) * 0.25 : samplePeriod;
                anchorTime = syncTime;
                if (++samples >= 8)
                {
                    locked = true;
                    samples = 0;
                    offGrid = 0;
                }
                return;
            }

            const double refreshes = static_cast<double>(syncTime - anchorTime) / periodTicks;
            const double nearest = static_cast<double>(static_cast<int64_t>(refreshes + (refreshes >= 0.0 ? 0.5 : -0.5)));
            const double error = refreshes - nearest;
            const double absError = error < 0.0 ? -error : error;
            if (absError > 0.12) ++offGrid;
            else
            {
                periodTicks += (samplePeriod - periodTicks) * 0.02;
                anchorTime = syncTime;
            }
            if (++samples >= Window)
            {
                variable = offGrid >= Window / 8;
                if (!variable && offGrid == 0) anchorTime = syncTime;
                samples = 0;
                offGrid = 0;
            }
        }

        double RefreshHz(int64_t frequency) const
        {
            return locked && periodTicks > 0.0 && frequency > 0
                ? static_cast<double>(frequency) / periodTicks : 0.0;
        }

        double AlignDelayMs(double delayMs, double frameMs, int64_t originTime, int64_t frequency, uint32_t syncInterval) const
        {
            if (!locked || variable || !syncInterval || !(periodTicks > 0.0) || frequency <= 0 || originTime <= 0)
                return delayMs;
            const double periodMs = periodTicks * 1000.0 / static_cast<double>(frequency);
            if (frameMs < periodMs * 1.9 || !(delayMs > 0.0)) return delayMs;

            const double desiredTime = static_cast<double>(originTime) + delayMs * static_cast<double>(frequency) / 1000.0;
            const double refreshes = (desiredTime - static_cast<double>(anchorTime)) / periodTicks;
            const double targetRefresh = static_cast<double>(static_cast<int64_t>(refreshes + (refreshes >= 0.0 ? 0.5 : -0.5)));
            const double alignedTime = static_cast<double>(anchorTime) + (targetRefresh - 0.25) * periodTicks;
            const double alignedMs = (alignedTime - static_cast<double>(originTime)) * 1000.0 / static_cast<double>(frequency);
            if (alignedMs <= 0.0 || alignedMs > frameMs * 0.9) return delayMs;
            return alignedMs;
        }
    };
}
