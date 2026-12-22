module;

#include <common.hxx>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <array>
#include <atomic>
#include <filesystem>
#include <renderer/frame_comparison.hpp>
#include <renderer/frame_pacing.hpp>
#include <frame_clock.hpp>

#include "FusionLog.hpp"

export module framegeneration;

import common;
import comvars;
import hdr;
import postfxstate;
import settings;
import screenquad;
import upscaler;
import vtablepatch;
import inireload;

#ifndef SAFE_RELEASE
#define SAFE_RELEASE(p) { if (p) { (p)->Release(); (p)=NULL; } }
#endif

// AMD FSR frame generation, run by the helper next to DLSS and FSR (see upscaler.ixx).
//
// - The upscaler's Evaluate prepares the frame generation with the frame's depth and motion vectors.
// - The finished scene before the HUD is copied into HudLess, right after the post processing. The HUD is what
//   differs from it, and the frame generation keeps it from the current frame instead of interpolating it. What is
//   drawn over the whole frame after the HUD, the console gamma and the HDR output, is drawn over the copy too.
// - Once the frame is finished, HUD and HDR output included, the back buffer is copied into Present and the helper
//   generates the frame between it and the previous one into Generated.
// - Frame Generation in the graphics menu (Advanced, with DLAA or FSR and AMD's frame generation library), deferred
//   (FrameGenerationDeferred, the default): the helper is handed the frame at its end and generates while the next frame
//   renders. The game's own Present is left out; a draw call of the render thread FrameGenerationShowGeneratedAt into the
//   next frame takes the generated frame from the helper and presents it, and one FrameGenerationDelay later presents
//   the rendered frame, which waits in PresentRT, both inside the game's scene, the back buffer left as it was found.
//   Without it the game presents the generated frame in place of its own, which the GPU waits for before it goes on, and
//   the rendered frame goes from a draw call FrameGenerationDelay into the next frame. A frame that ends before its
//   waiting frames went presents only the waiting rendered image.
// - Sharpening (CAS) is left out of the post processing and drawn over the frames as they are shown, the rendered and
//   the generated one, with the HUD left as it is (SharpenShownFrame in sharpening.ixx). Sharpened before the generation,
//   the shadow under a moving car went along with the ground in the generated frames and was shown twice.
// - Not in the menus, where nothing moves, nor with DLSS-IV loaded, which replays the game's D3D9 calls on a thread of
//   its own and so runs ahead of what the helper is handed.
// - [ANTIALIASING] in the ini: FrameGenerationDelay, FrameGenerationPacing; [DEBUG] FrameGenerationDebug (logs): 2 logs how
//   far between its neighbours a generated frame is (reads frames back, slow), 8 logs the pacing. The graphics menu's Debug
//   category (FrameGenerationDebugView) marks which frames reach the screen and shows the generated frames alone.

export namespace FrameGeneration
{
    using Sharpener = bool (*)(IDirect3DDevice9* device, IDirect3DTexture9* frame, IDirect3DTexture9* present, IDirect3DTexture9* hudLess,
        IDirect3DSurface9* target, float paperWhite);
}

namespace
{
    enum class Mode : int32_t
    {
        Off = 0,
        On = 1,
        ShowGenerated = 2,  // the generated frame replaces the rendered one
    };

    Mode mode = Mode::Off;
    float fDelay = 0.5f;            // of the frame's own time, between the generated and the rendered frame
    // FrameGenerationDeferred: the helper generates while the next frame renders, and both frames are presented inside
    // it, the generated one FrameGenerationShowGeneratedAt into it; the game's own Present is left out. Without it the
    // game's Present shows the generated frame, which the GPU waits for before it goes on with the next frame.
    bool bDeferredSetting = true;
    float fShowGeneratedAt = 0.2f;
    bool bAsyncCompute = true;      // FrameGenerationAsyncCompute: the helper generates on its compute queue
    bool bDeferredBroken = false;   // the game's Present did not come through the device: not deferred any more

    // HelperPresent in [ANTIALIASING], 1 by default: with DLAA or FSR the helper presents the frames through a flip model
    // swap chain on a window of its own over the game's, the game's Present is left out. With the frame generation it also
    // generates the frames and shows them, the rendered frame FrameGenerationDelay of the frame time after the generated one,
    // paced on a thread of its own: nothing comes back to the game, which neither waits for Generate nor presents inside its
    // next frame. The frame generation's sharpening of the shown frames is then left to the post processing.
    // HelperPresent 1: AMD's frame generation swap chain generates and paces the frames instead (FrameGenerationDelay
    // unused); 2: the helper's own pacing above.
    bool bLocalPresentation = false;  // local AA, including native DXR
    bool bHelperPresent = false;
    bool bAmdPacing = false;
    bool bHelperPresentBroken = false;  // the game's Present did not come through the device
    bool bPresentedByHelper = false;    // this frame
    HWND GameWindow = nullptr;          // the swap chain's, for the helper's window
    bool bGameWindowed = false;         // the helper's window can't show over exclusive fullscreen
    uint32_t GameSyncInterval = 1;

    // FrameGenerationDebug in [DEBUG], the logs
    namespace Debug
    {
        constexpr int32_t Similarity = 2;   // how much the generated frame differs from the rendered ones around it
        constexpr int32_t PacingLog = 8;    // the pacing on the CPU and the GPU, every 300 frames
        constexpr int32_t StagePresent = 16; // force a D3D9 copy before helper presentation
    }
    int32_t nDebug = 0;

    // The menu's FrameGenerationDebugView: bit 1 a square in the corner, magenta on generated frames and green on
    // rendered ones; bit 2 only the generated frames shown, to check the generation itself
    namespace DebugView
    {
        constexpr int32_t Marker = 1;
        constexpr int32_t ShowGenerated = 2;
    }
    int32_t GetDebugView()
    {
        static auto pref = FusionFixSettings.GetRef("PREF_FG_DEBUG_VIEW");
        return pref ? pref->get() : 0;
    }

    using PostFxPass::ColorTarget;
    using PostFxPass::CopySurface;
    ColorTarget PresentRT, GeneratedRT, HudLessRT;
    IDirect3DSurface9* SavedRT = nullptr; // exact back buffer format, never sampled
    D3DFORMAT savedFormat = D3DFMT_UNKNOWN;
    bool bHudLessCaptured = false;  // this frame
    RenderScene::PresentationRetry targetRetry;

    // Sharpening: the post processing leaves it to the frames as they are shown (SharpenShownFrame in sharpening.ixx), from
    // a frame into a target, with the finished frame and the one before the HUD to tell the HUD
    FrameGeneration::Sharpener Sharpen = nullptr;
    bool bSharpenDeferred = false;  // this frame
    // Both halves of a waiting pair use the same display transfer and HUD.
    bool bPendingSharpen = false;
    bool bMaskInGenerated = false;
    float PendingPaperWhite = 0.0f;
    uint32_t FrameNumber = 0;       // of the frame that ended last
    uint32_t HudLessFrame = 0;      // the frame HudLessRT holds
    uint32_t PendingFrame = 0;      // the frame the waiting frames came from
    uint32_t TargetWidth = 0;
    uint32_t TargetHeight = 0;
    bool bTargetsEightBit = false;

    // GTAIV.EFLC.FusionFix.FrameGeneration.log next to the plugin (FusionLog), each kind of failure once
    void Log(const char* format, ...)
    {
        va_list args;
        va_start(args, format);
        FusionLog::WriteV("FrameGeneration", "", format, args);
        va_end(args);
    }

    void LogOnce(int reason, const char* message)
    {
        static uint32_t logged = 0;
        if (logged & (1u << reason))
            return;
        logged |= 1u << reason;
        Log("%s", message);
    }

    // Pacing, render thread
    using Win32FrameClock::Now;
    RenderScene::PresentationCadence Cadence;
    DWORD RenderThread = 0;

    // PresentRT holds the real frame until it has been shown. Only a
    // deferred pair starts with an outstanding helper texture.
    RenderScene::PendingPresentation Pending;
    bool bSkipPresent = false;
    bool bDeferredFlow = false;             // the waiting frames came from the deferred flow
    int64_t pendingSince = 0; // the original pair's timestamp, even during a late retry

    // Logs the order the frames go in whenever it changes
    void LogFlow(bool deferred)
    {
        static int logged = -1;
        if (logged == int(deferred))
            return;
        logged = int(deferred);
        Log(deferred ? "Generated frames: made while the next frame renders, both frames shown inside it"
                     : "Generated frames: shown by the game's Present at the frame's end, the rendered one inside the next frame");
    }
    bool bInPresent = false;
    bool bRetryAtEnd = false;       // retry the real image after the final draw
    bool bEndOfFrameOnly = false;   // the runtime refused a Present inside the game's scene
    bool bBackBufferDrawn = false;  // the post processing of this frame began: the back buffer has the frame from then on
    RenderScene::PresentationWindow PendingWindow;
    LARGE_INTEGER GeneratedAt{};

    double Ms(LARGE_INTEGER from, LARGE_INTEGER to)
    {
        return Win32FrameClock::Milliseconds(to.QuadPart - from.QuadPart);
    }

    void SchedulePresent(LARGE_INTEGER from, double fraction)
    {
        const double ms = std::clamp(Cadence.milliseconds * fraction, 0.0, 50.0);
        PendingWindow.Schedule(from.QuadPart, static_cast<int64_t>(ms * static_cast<double>(Win32FrameClock::Frequency()) / 1000.0));
    }

    void ScheduleRenderedFrame(LARGE_INTEGER generated)
    {
        GeneratedAt = generated;
        SchedulePresent(generated, fDelay);
    }

    double ScheduledGapMs()
    {
        return Win32FrameClock::Milliseconds(PendingWindow.target - GeneratedAt.QuadPart);
    }

    // Statistics of the pacing, logged every few seconds
    struct PacingStats
    {
        uint32_t pairs = 0, late = 0, singles = 0, lateSingles = 0;
        double frameMs = 0.0, gapMs = 0.0, gapMin = 1e9, gapMax = 0.0;
        RenderScene::PresentationError error;

        int64_t lastRendered = 0;
        uint32_t lastFrame = 0;
        RenderScene::PresentationBalance balance;

        void Add(LARGE_INTEGER rendered, bool wasLate)
        {
            if (GeneratedAt.QuadPart)
                AddPair(rendered, wasLate);
            else
            {
                ++singles;
                lateSingles += wasLate;
            }
            if (pairs + singles >= 300) Report();
            lastRendered = GeneratedAt.QuadPart ? rendered.QuadPart : 0;
            lastFrame = PendingFrame;
        }

        void AddPair(LARGE_INTEGER rendered, bool wasLate)
        {
            const double gap = Ms(GeneratedAt, rendered);
            // Both timestamps come from successful Present calls only in
            // deferred mode. Do not join across skipped pairs or cuts.
            if (bDeferredFlow && RenderScene::ConsecutiveFrames(lastFrame, PendingFrame))
                balance.Record(lastRendered, GeneratedAt.QuadPart, rendered.QuadPart, Win32FrameClock::Frequency());
            ++pairs;
            late += wasLate;
            frameMs += Cadence.milliseconds;
            gapMs += gap;
            error.Record(gap,ScheduledGapMs());
            gapMin = std::min(gapMin, gap);
            gapMax = std::max(gapMax, gap);
        }

        void Report()
        {
            if (pairs)
                Log("Pacing over %u pairs: frame %.2f ms, rendered frame %.2f ms after the generated one (%.2f..%.2f, aimed at %.2f), %u late, absolute error %.2f ms (peak %.2f)",
                    pairs, frameMs / pairs, gapMs / pairs, gapMin, gapMax, error.targetMs / pairs, late,
                    error.absoluteMs / pairs, error.peakMs);
            if (singles)
                Log("Rendered alone in %u waiting frames (%u at frame end)", singles, lateSingles);
            if (balance.samples)
                Log("Deferred rendered to generated Present: %.2f ms (peak %.2f, %u measured), back to rendered %.2f ms, "
                    "absolute gap difference %.2f ms (peak %.2f)",
                    balance.firstMs / balance.samples, balance.firstPeakMs, balance.samples,
                    balance.secondMs / balance.samples, balance.differenceMs / balance.samples, balance.peakDifferenceMs);
            *this = {};
        }
    } Stats;

    uint32_t DrawsThisFrame = 0;

    // ---------------------------------------------------------------------------------------------
    // Where in the next frame the rendered frame goes (FrameGenerationPacing)
    //
    // The frames reach the screen when the GPU gets to their Present in its commands, which it runs in order, and the
    // render thread usually runs ahead of it: the time on the CPU says little about the time on the GPU.
    // 0: the time on the CPU, FrameGenerationDelay of the smoothed frame time after the generated frame.
    // 1: the draw calls, FrameGenerationDelay of the previous frames' draw calls.
    // 2: the GPU: timestamps through the frame tell the draw call the GPU passes FrameGenerationDelay of its frame at,
    //    read back a few frames later without waiting. Until then use draw counts.
    //    Deferred mode bounds both predictions by the current pair's clock.
    //    Deferred, the generated frame goes FrameGenerationShowGeneratedAt into the frame and the rendered one
    //    FrameGenerationDelay after it, each by these rules.
    int32_t nPacing = 2;
    double DrawsEma = 0.0;          // draw calls of a frame, smoothed
    double TargetDraws[2]{};        // the draw calls for 2, the generated frame's and the rendered frame's, smoothed; 0 while unknown

    // Where in the frame a waiting frame goes: 0 the generated one (deferred), 1 the rendered one
    double Aim(int which)
    {
        if (which == 0)
            return bDeferredFlow ? fShowGeneratedAt : 0.0;
        return bDeferredFlow ? std::min(fShowGeneratedAt + fDelay, 0.98f) : fDelay;
    }

    uint32_t DueDraws[2]{};

    void UpdateDrawThresholds()
    {
        for (int which = 0; which < 2; ++which)
            DueDraws[which] = RenderScene::PresentationDraw(nPacing == 2 ? TargetDraws[which] : 0.0,
                DrawsEma, Aim(which));
    }

    // Aim for 32 samples and leave room for a sudden increase in draw
    // count. Always reserve the last timestamp for the frame boundary.
    constexpr size_t MaxCheckpoints = 128;
    struct GpuFrame
    {
        IDirect3DQuery9* disjoint = nullptr;
        IDirect3DQuery9* frequency = nullptr;
        IDirect3DQuery9* generated = nullptr;
        IDirect3DQuery9* presented = nullptr;       // rendered image ready, before Present or late EndScene
        std::array<IDirect3DQuery9*, MaxCheckpoints> queries{};
        std::array<uint32_t, MaxCheckpoints> draws{};
        RenderScene::FrameTimeline<MaxCheckpoints> timeline;
        size_t count = 0;
        size_t gamePresent = 0;                    // immediate generated flip, zero if unobserved
        size_t evaluate = 0;                       // index of the pre-Evaluate stamp, zero is the frame start
        bool evaluated = false;
        bool presentAfterEvaluate = false;
        bool discard = false;                       // the draw counter reset during this recording
        bool diagnostics = false;
        bool hadGenerated = false;
        bool hadPresent = false;
        bool latePresent = false;
        uint32_t presentedDraw = 0;
        double gapTargetMs = 0.0;
        bool issued = false;                        // the frame is over, its results are awaited
    };
    std::array<GpuFrame, 4> GpuFrames;
    uint32_t GpuSlot = 0;
    DWORD gpuTimingFailedAt = 0;
    bool bGpuTimingActive = false;
    bool bGpuRecording = false;
    uint32_t CheckpointEvery = 64;
    uint32_t NextCheckpoint = 64;
    RenderScene::DrawFreeInterval EvaluateInterval;

    struct GpuPacingStats
    {
        uint32_t frames = 0, presents = 0, exchanges = 0;
        RenderScene::GpuPresentationGaps gaps;
        double exchangeMs = 0.0;
        double frameMs = 0.0, at = 0.0, atMin = 1e9, atMax = 0.0, aimed = 0.0;
        double actualDraw = 0.0, targetDraw = 0.0, totalDraws = 0.0;
    } GpuStats;

    void ResetPacingTargets()
    {
        TargetDraws[0] = TargetDraws[1] = 0.0;
        // A settings reload or query failure can occur during a pending pair.
        UpdateDrawThresholds();
        EvaluateInterval = {};
        Stats = {};
        GpuStats = {};
        // Old timelines can be sampled at a new aim, but their measured
        // presents belong to the previous aim.
        for (auto& f : GpuFrames)
        {
            f.hadGenerated = f.hadPresent = false;
            f.presentAfterEvaluate = false;
        }
    }

    void ReleaseGpuTiming(bool deviceReset = false)
    {
        if (deviceReset) gpuTimingFailedAt = 0;
        if (!bGpuTimingActive) return;
        if (bGpuRecording && !deviceReset)
            GpuFrames[GpuSlot].disjoint->Issue(D3DISSUE_END);
        bGpuRecording = bGpuTimingActive = false;
        if (!deviceReset) ResetPacingTargets();
        for (auto& f : GpuFrames)
        {
            SAFE_RELEASE(f.disjoint);
            SAFE_RELEASE(f.frequency);
            SAFE_RELEASE(f.generated);
            SAFE_RELEASE(f.presented);
            for (auto& q : f.queries)
                SAFE_RELEASE(q);
            f = {};
        }
    }

    bool Checkpoint(IDirect3DDevice9* device, uint32_t draw)
    {
        auto& f = GpuFrames[GpuSlot];
        if (f.count >= MaxCheckpoints) return false;
        auto& query = f.queries[f.count];
        if ((!query && FAILED(device->CreateQuery(D3DQUERYTYPE_TIMESTAMP, &query))) ||
            !query || FAILED(query->Issue(D3DISSUE_END))) return false;
        f.draws[f.count++] = draw;
        return true;
    }

    void SuspendGpuTiming()
    {
        ReleaseGpuTiming();
        gpuTimingFailedAt = PostFxPass::PassTargetFailureTime();
        LogOnce(8, "GPU timestamps unavailable, pacing by draw count and retrying in two seconds");
    }

    // Poll in submission order, including across a ring wrap. A pending
    // older frame must never pull the smoothed target back after a newer one.
    bool ReadGpuFrames()
    {
        for (size_t step = 1; step <= GpuFrames.size(); ++step)
        {
            auto& f = GpuFrames[(GpuSlot + step) % GpuFrames.size()];
            if (!f.issued) continue;
            auto& timeline = f.timeline;
            HRESULT status = S_OK;
            const bool validClock = timeline.CheckClock([&]
            {
                BOOL disjoint = TRUE;
                status = f.disjoint->GetData(&disjoint, sizeof(disjoint), 0);
                return status == S_OK && !disjoint;
            });
            if (!validClock)
            {
                if (status != S_OK) return status == S_FALSE;
                f.issued = false;
                continue;
            }

            auto read = [&](size_t i, uint64_t& time)
            {
                status = f.queries[i]->GetData(&time, sizeof(time), 0);
                return status == S_OK;
            };
            double draws[2]{};
            const int first = bDeferredFlow ? 0 : 1;
            const size_t origin = bDeferredFlow ? 0 : f.gamePresent;
            bool valid = true;
            for (int which = first; which < 2 && valid; ++which)
                valid = timeline.DrawAt(f.draws, f.count, Aim(which), read, draws[which], origin);
            if (status != S_OK) return status == S_FALSE;
            // Only deferred GPU pacing needs both exchange edges for the
            // decision. Resolve them before updating either moving average
            // so that a pending checkpoint cannot count this frame twice.
            const bool split = bDeferredFlow && nPacing == 2;
            const bool diagnose = f.diagnostics && (nDebug & Debug::PacingLog);
            const bool edges = valid && (split || diagnose) && f.evaluated && f.evaluate + 1 < f.count - 1 &&
                timeline.Fetch(f.evaluate, read) && timeline.Fetch(f.evaluate + 1, read);
            if (split && status != S_OK) return status == S_FALSE;
            f.issued = false;
            if (!valid) continue;
            for (int which = first; which < 2; ++which)
            {
                auto& target = TargetDraws[which];
                target = target > 0.0 ? target + (draws[which] - target) * 0.25 : draws[which];
            }

            // Never smear the helper wait over hundreds of geometry draws.
            // Reuse timestamps already fetched in either binary search.
            const auto& times = timeline.times;
            const bool exchange = edges &&
                EvaluateInterval.Observe(times.front(), times[f.evaluate], times[f.evaluate + 1], times[f.count - 1]);

            // Fractions need no clock frequency. Optional logging cannot
            // delay or invalidate the pacing decision for this frame.
            if (!diagnose) continue;
            UINT64 frequency = 0, presented = 0;
            if (f.frequency->GetData(&frequency, sizeof(frequency), 0) != S_OK || !frequency) continue;
            const double total = static_cast<double>(times[f.count - 1] - times.front());
            auto& g = GpuStats;
            ++g.frames;
            g.frameMs += total * 1000.0 / static_cast<double>(frequency);
            if (exchange)
            {
                ++g.exchanges;
                g.exchangeMs += static_cast<double>(times[f.evaluate + 1] - times[f.evaluate]) * 1000.0 / static_cast<double>(frequency);
            }
            if (f.hadPresent && f.presented->GetData(&presented, sizeof(presented), 0) == S_OK &&
                presented >= times[origin] && presented <= times[f.count - 1])
            {
                double at = static_cast<double>(presented - times.front()) / total;
                ++g.presents;
                // Compare the actual hook, GPU target and frame length over
                // the same measured presents. The live draw EMA can already
                // belong to a different workload when the queries return.
                g.actualDraw += f.presentedDraw;
                g.targetDraw += draws[1];
                g.totalDraws += f.draws[f.count - 1];
                g.at += at;
                g.aimed += std::min(1.0, Aim(1) + static_cast<double>(times[origin] - times.front()) / total);
                g.atMin = std::min(g.atMin, at);
                g.atMax = std::max(g.atMax, at);
                // The immediate marker was already read by DrawAt.
                UINT64 generated = times[origin];
                if (f.hadGenerated && (origin || (f.generated && f.generated->GetData(&generated, sizeof(generated), 0) == S_OK)))
                    g.gaps.Record(times.front(),generated,presented,times[f.count-1],frequency,f.latePresent,f.gapTargetMs,Aim(0));
            }
            if (g.frames >= 300)
            {
                Log("GPU pacing (FrameGenerationPacing %d) over %u frames: %.2f ms of GPU work a frame, rendered frame presented at %.2f of it (%.2f..%.2f, aimed at %.2f, %u measured), draw call %.0f of %.0f (target %.0f)",
                    nPacing, g.frames, g.frameMs / g.frames, g.presents ? g.at / g.presents : 0.0, g.presents ? g.atMin : 0.0, g.presents ? g.atMax : 0.0,
                    g.presents ? g.aimed / g.presents : Aim(1), g.presents, g.presents ? g.actualDraw / g.presents : 0.0, g.presents ? g.totalDraws / g.presents : 0.0,
                    g.presents ? g.targetDraw / g.presents : 0.0);
                const auto& gaps = g.gaps;
                if (gaps.samples)
                {
                    // The game controls the first flip in immediate mode.
                    if (bDeferredFlow)
                        Log("GPU generated Present at %.2f of frame (aimed at %.2f, %u measured), absolute error %.2f ms (peak %.2f)",
                            gaps.generatedFractionSum / gaps.samples, Aim(0), gaps.samples,
                            gaps.generatedError.absoluteMs / gaps.samples, gaps.generatedError.peakMs);
                    Log("GPU generated to rendered Present: %.2f ms (%.2f..%.2f, %u measured, %u late), aimed at %.2f ms, absolute error %.2f ms (peak %.2f)",
                        gaps.totalMs / gaps.samples, gaps.minimumMs, gaps.maximumMs, gaps.samples, gaps.late,
                        gaps.error.targetMs / gaps.samples, gaps.error.absoluteMs / gaps.samples, gaps.error.peakMs);
                }
                if (gaps.late)
                    Log("GPU generated to late rendered Present: %.2f ms (%u measured)", gaps.lateMs / gaps.late, gaps.late);
                if (g.exchanges)
                    Log("GPU Evaluate including copies and wait: %.2f ms (%u measured)", g.exchangeMs / g.exchanges, g.exchanges);
                g = {};
            }
        }
        return true;
    }

    // Render thread, where one frame ends and the next begins: closes the frame's timestamps, opens the next one's
    void NextGpuFrame(IDirect3DDevice9* device)
    {
        if (mode != Mode::On || bEndOfFrameOnly || (nPacing != 2 && !(nDebug & Debug::PacingLog)))
        {
            ReleaseGpuTiming();
            return;
        }
        if (PostFxPass::PassTargetCoolingDown(gpuTimingFailedAt)) return;
        bGpuTimingActive = true;
        if (bGpuRecording)
        {
            auto& f = GpuFrames[GpuSlot];
            // A frame without an interior checkpoint cannot predict a draw.
            // Still end its disjoint query, but never let it stall the ring.
            const bool measure = !f.discard && f.timeline.ValidCount(f.count + 1) && f.count > f.gamePresent + 1;
            if (measure && f.diagnostics && FAILED(f.frequency->Issue(D3DISSUE_END))) f.diagnostics = false;
            const bool last = !measure || Checkpoint(device, DrawsThisFrame);
            const bool ended = SUCCEEDED(f.disjoint->Issue(D3DISSUE_END));
            bGpuRecording = false;
            if (!last || !ended) return SuspendGpuTiming();
            f.issued = measure;
        }
        if (!ReadGpuFrames()) return SuspendGpuTiming();

        GpuSlot = (GpuSlot + 1) % GpuFrames.size();
        auto& f = GpuFrames[GpuSlot];
        // Results that never came in four frames are dropped
        f.issued = false;
        f.timeline.Reset();
        f.count = f.evaluate = f.gamePresent = 0;
        f.evaluated = f.presentAfterEvaluate = false;
        f.discard = false;
        f.hadGenerated = f.hadPresent = false;
        const auto ensure = [&](IDirect3DQuery9*& query, D3DQUERYTYPE type)
        {
            return query || (SUCCEEDED(device->CreateQuery(type, &query)) && query);
        };
        f.diagnostics = (nDebug & Debug::PacingLog) &&
            ensure(f.frequency, D3DQUERYTYPE_TIMESTAMPFREQ) && ensure(f.presented, D3DQUERYTYPE_TIMESTAMP);
        if (f.diagnostics) ensure(f.generated, D3DQUERYTYPE_TIMESTAMP);
        if (!ensure(f.disjoint, D3DQUERYTYPE_TIMESTAMPDISJOINT) || FAILED(f.disjoint->Issue(D3DISSUE_BEGIN)))
            return SuspendGpuTiming();

        // DrawsThisFrame still holds the previous frame's total here.
        bGpuRecording = true;
        if (!Checkpoint(device, 0)) return SuspendGpuTiming();
        CheckpointEvery = std::max(16u, static_cast<uint32_t>(DrawsEma / 32.0));
        NextCheckpoint = CheckpointEvery;
    }
    // Debug::Similarity: the generated frame and the rendered ones before and after it, read back small. A frame
    // between them differs from both; a copy of one of them doesn't differ from it.
    constexpr UINT SmallWidth = 64, SmallHeight = 40;
    IDirect3DSurface9* SmallRT = nullptr;
    IDirect3DSurface9* SmallMemory = nullptr;
    RenderScene::FrameComparison<SmallWidth, SmallHeight> comparison;
    DWORD comparisonFailedAt = 0;

    struct SimilarityStats
    {
        uint32_t frames = 0, hudLessFrames = 0, olderFrames = 0;
        double toPrevious = 0.0, toCurrent = 0.0, toBlend = 0.0, between = 0.0, hudLessDiffers = 0.0;
        double toOlder = 0.0, olderToPrevious = 0.0, toGenerated = 0.0;
    } Similar;

    // Scale all three images before the single blocking readback. The
    // generated image is only useful for consecutive, uninterrupted pairs.
    bool CompareGenerated(IDirect3DDevice9* device, bool interpolated)
    {
        constexpr UINT height = 3 * SmallHeight;
        if (!SmallRT && (FAILED(device->CreateRenderTarget(SmallWidth, height, D3DFMT_A8R8G8B8,
            D3DMULTISAMPLE_NONE, 0, FALSE, &SmallRT, nullptr)) || !SmallRT)) return false;
        if (!SmallMemory && (FAILED(device->CreateOffscreenPlainSurface(SmallWidth, height, D3DFMT_A8R8G8B8,
            D3DPOOL_SYSTEMMEM, &SmallMemory, nullptr)) || !SmallMemory)) return false;
        const auto scale = [&](const ColorTarget& target, LONG row)
        {
            constexpr LONG h = SmallHeight;
            const RECT area{ 0, row * h, SmallWidth, (row + 1) * h };
            return SUCCEEDED(device->StretchRect(target.surface, nullptr, SmallRT, &area, D3DTEXF_LINEAR));
        };
        if (!scale(PresentRT, 0) || !scale(HudLessRT, 1) || (interpolated && !scale(GeneratedRT, 2)) ||
            FAILED(device->GetRenderTargetData(SmallRT, SmallMemory))) return false;

        D3DLOCKED_RECT locked{};
        if (FAILED(SmallMemory->LockRect(&locked, nullptr, D3DLOCK_READONLY))) return false;
        const bool valid = locked.pBits && locked.Pitch >= LONG(4 * SmallWidth);
        const auto sample = comparison.Observe(FrameNumber, static_cast<const uint8_t*>(locked.pBits),
            valid ? size_t(locked.Pitch) : 0, interpolated);
        if (FAILED(SmallMemory->UnlockRect()) || !valid) return false;

        comparisonFailedAt = 0;
        auto& m = Similar;
        ++m.hudLessFrames;
        m.hudLessDiffers += sample.hudFraction;
        if (sample.motion <= 0.5) return true;
        ++m.frames;
        m.between += sample.motion;
        m.toPrevious += sample.toPrevious;
        m.toCurrent += sample.toCurrent;
        m.toBlend += sample.toBlend;
        if (sample.lagAvailable)
        {
            ++m.olderFrames;
            m.toOlder += sample.toOlder;
            m.olderToPrevious += sample.olderToPrevious;
            m.toGenerated += sample.toGenerated;
        }
        if (m.frames < 100) return true;
        Log("Generated frames over %u moving frames: they differ from the rendered frame before by %.2f, from the one after by %.2f and from the average of the two by %.2f of what those two differ by (%.1f on average); the frame before the HUD differs from the finished one over %.0f%% of the screen (%u frames)",
            m.frames, m.toPrevious / m.frames, m.toCurrent / m.frames, m.toBlend / m.frames, m.between / m.frames,
            m.hudLessFrames ? 100.0 * m.hudLessDiffers / m.hudLessFrames : 0.0, m.hudLessFrames);
        if (m.olderFrames)
            Log("  the same frames against the ones before: %.2f from the rendered frame two back, which is %.2f from the one before; %.2f from the generated frame before (%u frames)",
                m.toOlder / m.olderFrames, m.olderToPrevious / m.olderFrames, m.toGenerated / m.olderFrames, m.olderFrames);
        m = {};
        return true;
    }

    void ResetPacingPredictions(int64_t anchor)
    {
        Cadence = {anchor};
        DrawsEma = 0.0;
        ResetPacingTargets();
        // Older GPU samples can arrive up to a ring length after a cut.
        for (auto& f : GpuFrames) f.issued = false;
    }

    void ResetPacing(int64_t anchor = 0)
    {
        ResetPacingPredictions(anchor);
        // Keep the disjoint query paired until the next boundary. Its
        // timestamps no longer refer to one continuous draw counter.
        if (bGpuRecording) GpuFrames[GpuSlot].discard = true;
        DrawsThisFrame = 0;
        Pending = {};
        bRetryAtEnd = bSkipPresent = false;
        bDeferredFlow = false;
        comparison.Reset();
        Upscaler::ResetGenerationHistory();
    }

    std::atomic<bool> resetAfterDeviceLoss{ false };

    bool WaitingForTargets()
    {
        return targetRetry.after && targetRetry.Waiting(GetTickCount64());
    }

    bool DeviceUnavailable()
    {
        // A manual flip can report loss before the game sees its own Present.
        return rage::grcDevice::IsDeviceLost() || Upscaler::IsDxvkDeviceLost() ||
            (targetRetry.deviceLost && WaitingForTargets());
    }

    // A bridge transfer can detect a lost Vulkan device before the game
    // starts a D3D9 reset. Drop the whole pair before any fallback draws.
    bool AbortLostFrame()
    {
        if (!DeviceUnavailable()) return false;
        ResetPacing();
        bGpuRecording = false;
        FusionFix::bFrameGenerationPresenting = false;
        return true;
    }

    bool TargetIdle(const ColorTarget& target)
    {
        return Upscaler::TargetCopiesComplete(target.texture);
    }

    void ReleaseComparison()
    {
        SAFE_RELEASE(SmallRT);
        SAFE_RELEASE(SmallMemory);
        comparison.Reset();
        comparisonFailedAt = 0;
        Similar = {};
    }

    void LogTargets()
    {
        Log("Targets %ux%u %s, present %d, pre-HUD %d, generated %d, saved %d (format %d)", TargetWidth, TargetHeight,
            bTargetsEightBit ? "A8R8G8B8" : "A16B16G16R16F", !!PresentRT, !!HudLessRT, !!GeneratedRT, !!SavedRT,
            SavedRT ? int(savedFormat) : 0);
    }

    // Only after handing off to the helper or disabling generation.
    // SavedRT never leaves D3D9. Other targets can still be in a bridge
    // copy, so defer just those releases until a later frame.
    void ReleaseManualTargets(bool keepPresent)
    {
        const bool releasePresent = !keepPresent && PresentRT;
        const bool releaseHud = mode == Mode::Off && HudLessRT;
        if (!releasePresent && !releaseHud && !GeneratedRT && !SavedRT && !SmallRT && !SmallMemory && !comparisonFailedAt) return;
        if (Pending || DeviceUnavailable()) return;

        bool changed = SavedRT != nullptr;
        SAFE_RELEASE(SavedRT);
        if (TargetIdle(GeneratedRT)) changed |= GeneratedRT.Release();
        if (releasePresent && TargetIdle(PresentRT)) changed |= PresentRT.Release();
        if (releaseHud && TargetIdle(HudLessRT))
        {
            changed |= HudLessRT.Release();
            HudLessFrame = 0;
        }
        if (SmallRT || SmallMemory || comparisonFailedAt) ReleaseComparison();
        if (changed) LogTargets();
    }

    void ReleaseTargets(bool deviceReset = false)
    {
        // Device reset can run on the main thread. The render thread owns interpolation history.
        Pending = {};
        bRetryAtEnd = bSkipPresent = false;
        if (deviceReset) resetAfterDeviceLoss = true;
        else ResetPacing();
        ReleaseGpuTiming(deviceReset);
        ReleaseComparison();
        PresentRT.Release();
        GeneratedRT.Release();
        HudLessRT.Release();
        SAFE_RELEASE(SavedRT);
        TargetWidth = TargetHeight = 0;
        targetRetry = {};
        bHudLessCaptured = false;
        HudLessFrame = 0;
    }

    enum class Targets { Present, Capture, ManualGeneration };

    // Add targets as needed without discarding a pre-HUD capture of this frame.
    bool CreateTargets(IDirect3DDevice9* device, const D3DSURFACE_DESC& desc, Targets use)
    {
        const auto width = desc.Width, height = desc.Height;
        const bool present = use != Targets::Capture;
        const bool hudLess = use != Targets::Present;
        const bool full = use == Targets::ManualGeneration;
        const bool save = full && mode == Mode::On;
        // The game resets the device on the main thread while this thread draws: a target made now would be alive at the
        // Reset (DD3D80), and the ones there may be released under it
        if (!width || !height || DeviceUnavailable())
            return false;
        bool eightBit = Upscaler::IsPresentEightBit();
        const bool same = TargetWidth == width && TargetHeight == height && bTargetsEightBit == eightBit;
        if (SavedRT && (mode != Mode::On || (save && savedFormat != desc.Format)))
            SAFE_RELEASE(SavedRT);
        if (same && (!present || PresentRT) && (!hudLess || HudLessRT) && (!full || GeneratedRT) && (!save || SavedRT))
            return true;
        if (!same)
        {
            if (!TargetIdle(PresentRT) || !TargetIdle(HudLessRT) || !TargetIdle(GeneratedRT)) return false;
            ReleaseTargets();
            TargetWidth = width;
            TargetHeight = height;
            bTargetsEightBit = eightBit;
        }
        else if (WaitingForTargets())
            return false;

        const auto format = eightBit ? D3DFMT_A8R8G8B8 : D3DFMT_A16B16G16R16F;
        const auto make = [&](ColorTarget& target)
        {
            return target || target.Create(device, width, height, format);
        };
        bool made = (!present || make(PresentRT)) && (!hudLess || make(HudLessRT)) && (!full || make(GeneratedRT));
        if (made && save && !SavedRT)
        {
            // The helper format can differ from the actual back buffer.
            // Avoid an extra format conversion on save and restore.
            savedFormat = desc.Format;
            made = SUCCEEDED(RageDirect3DDevice9::RealDevice(device)->CreateRenderTarget(width, height, savedFormat,
                D3DMULTISAMPLE_NONE, 0, FALSE, &SavedRT, nullptr)) && SavedRT;
        }
        if (!made)
        {
            // Keep the valid pre-HUD and rendered images for the fallback.
            targetRetry.Defer(GetTickCount64());
            return false;
        }
        targetRetry = {};
        LogTargets();
        return true;
    }

    // DebugView::Marker: which of the frames reach the screen
    void Mark(IDirect3DDevice9* device, IDirect3DSurface9* backBuffer, bool generated)
    {
        if (!(GetDebugView() & DebugView::Marker))
            return;
        RECT square{ 0, 0, 64, 64 };
        device->ColorFill(backBuffer, &square, generated ? D3DCOLOR_XRGB(255, 0, 255) : D3DCOLOR_XRGB(0, 255, 0));
    }

    // A section of the PostFx profiler, when it runs
    void Profile(IDirect3DDevice9* device, Upscaler::ProfilePart part, bool begin)
    {
        if (Upscaler::Profile)
            Upscaler::Profile(device, part, begin);
    }

    bool SharpenFrame(IDirect3DDevice9* device, const ColorTarget& frame, IDirect3DSurface9* target,
        const ColorTarget& beforeHud, float paperWhite)
    {
        return Sharpen && frame && PresentRT && beforeHud &&
            Sharpen(device, frame.texture, PresentRT.texture, beforeHud.texture, target, paperWhite);
    }

    bool FillFrameBuffer(IDirect3DDevice9* device, IDirect3DSurface9* backBuffer, bool generated,
                         bool sharpen, const ColorTarget& mask, float paperWhite)
    {
        const auto& frame = generated ? GeneratedRT : PresentRT;
        const bool filled = (sharpen && SharpenFrame(device, frame, backBuffer, mask, paperWhite)) ||
            CopySurface(device, frame.surface, backBuffer);
        if (!filled) return false;
        Mark(device, backBuffer, generated);
        return true;
    }

    void PresentFrame(IDirect3DDevice9* device, bool late);

    void PresentWaiting(IDirect3DDevice9* device, bool late)
    {
        auto start = Upscaler::TimingStart();
        Profile(device, Upscaler::ProfilePart::FrameGenerationPresent, true);
        bInPresent = true;
        PresentFrame(device, late);
        bInPresent = false;
        Profile(device, Upscaler::ProfilePart::FrameGenerationPresent, false);
        Upscaler::TimingAdd(Upscaler::TimingPart::FrameGenerationPresent, start);
    }

    using RenderScene::PresentOutcome;

    bool LostDuringPresentation(HRESULT result)
    {
        return result == D3DERR_DEVICELOST || result == D3DERR_DEVICENOTRESET;
    }

    PresentOutcome WaitingFailure(bool generated, bool late, HRESULT endScene, HRESULT present, HRESULT beginScene,
                                  HRESULT acquire = S_FALSE)
    {
        const auto outcome = LostDuringPresentation(endScene) || LostDuringPresentation(present) ||
            LostDuringPresentation(beginScene) || LostDuringPresentation(acquire)
            ? PresentOutcome::DeviceLost : PresentOutcome::Failed;
        static uint64_t reportAfter = 0;
        const auto now = GetTickCount64();
        if (now < reportAfter) return outcome;
        reportAfter = now + 10000;
        const char* stage = FAILED(endScene) ? "EndScene" : FAILED(beginScene) ? "BeginScene" :
            FAILED(acquire) || present == D3D_OK ? "GetBackBuffer" : "Present";
        Log("Waiting %s frame %u failed at %s (%s), EndScene 0x%08lX, Present 0x%08lX, BeginScene 0x%08lX, GetBackBuffer 0x%08lX",
            generated ? "generated" : "rendered", PendingFrame, stage, late ? "frame end" : "draw",
            static_cast<unsigned long>(endScene), static_cast<unsigned long>(present), static_cast<unsigned long>(beginScene),
            static_cast<unsigned long>(acquire));
        return outcome;
    }

    PresentOutcome PresentImage(IDirect3DDevice9* device, IDirect3DSurface9*& backBuffer, bool late, bool generated, bool keep)
    {
        // Saving the current scene can stall before a late fill.
        if (late && RenderScene::FrameExpired(pendingSince, Now().QuadPart, Win32FrameClock::Frequency()))
            return PresentOutcome::Expired;
        const auto& mask = bMaskInGenerated ? GeneratedRT : (HudLessFrame == PendingFrame ? HudLessRT : PresentRT);
        if (!FillFrameBuffer(device, backBuffer, generated, bPendingSharpen, mask, PendingPaperWhite))
        {
            LogOnce(5, "A waiting frame could not be put into the back buffer");
            return PresentOutcome::RetryAtEnd;
        }
        // S_FALSE denotes a skipped call in the diagnostic.
        HRESULT endScene = S_FALSE, hr = S_FALSE, beginScene = S_FALSE;
        auto presentedAt = Now();

        // Saving the current scene or filling the back buffer can stall.
        bool expired = RenderScene::FrameExpired(pendingSince, presentedAt.QuadPart, Win32FrameClock::Frequency());
        if (!expired)
        {
            if (bGpuRecording && GpuFrames[GpuSlot].diagnostics)
            {
                auto& f = GpuFrames[GpuSlot];
                if (generated)
                    f.hadGenerated = f.generated && SUCCEEDED(f.generated->Issue(D3DISSUE_END));
                else if (GeneratedAt.QuadPart)
                {
                    f.hadPresent = SUCCEEDED(f.presented->Issue(D3DISSUE_END));
                    f.presentedDraw = DrawsThisFrame;
                    f.latePresent = late;
                    if (f.hadGenerated) f.gapTargetMs = ScheduledGapMs();
                }
            }
            // EndScene can release streams that the game still needs. Only
            // bracket a late Present, after the last draw of the frame.
            if (late) endScene = device->EndScene();
            if (SUCCEEDED(endScene))
            {
                // EndScene may flush a backlog. Pair it with BeginScene even
                // when the wait made this image too old to present.
                if (late)
                {
                    presentedAt = Now();
                    expired = RenderScene::FrameExpired(pendingSince, presentedAt.QuadPart, Win32FrameClock::Frequency());
                }
                if (!expired) hr = device->Present(nullptr, nullptr, nullptr, nullptr);
                if (late) beginScene = device->BeginScene();
            }
            if (hr != D3D_OK && bGpuRecording)
            {
                auto& f = GpuFrames[GpuSlot];
                if (generated) f.hadGenerated = false;
                else f.hadPresent = false;
            }
        }

        // Only a successful flip rotates the back buffer. Keep the new
        // reference for the next image or for restoring the saved scene.
        if (keep && hr == D3D_OK)
        {
            SAFE_RELEASE(backBuffer);
            const auto acquire = device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer);
            if (FAILED(acquire) || !backBuffer)
            {
                SAFE_RELEASE(backBuffer);
                return WaitingFailure(generated, late, endScene, hr, beginScene, acquire);
            }
        }
        if (FAILED(beginScene))
            return WaitingFailure(generated, late, endScene, hr, beginScene);
        if (expired) return PresentOutcome::Expired;
        if (!late && hr == D3DERR_INVALIDCALL)
        {
            Log("Present inside the game's scene was refused, switching to end-of-frame presentation");
            bEndOfFrameOnly = true;
            return PresentOutcome::RetryAtEnd;
        }
        if (hr != D3D_OK)
            return WaitingFailure(generated, late, endScene, hr, beginScene);

        if (generated)
            ScheduleRenderedFrame(presentedAt);
        else if (nDebug & Debug::PacingLog)
            Stats.Add(presentedAt, late);
        return PresentOutcome::Shown;
    }

    PresentOutcome ShowWaiting(IDirect3DDevice9* device, IDirect3DSurface9*& backBuffer, bool late)
    {
        SavedFrameTargets targets(device);
        const bool bound = targets.Primary() == backBuffer;
        // The game clears the whole back buffer at the start of post processing.
        const bool keep = late || bBackBufferDrawn || bound;
        if (!targets || (keep && !CopySurface(device, backBuffer, SavedRT)))
        {
            targets.Discard();
            LogOnce(15, "Could not save the render targets or back buffer before a waiting frame");
            return PresentOutcome::RetryAtEnd;
        }

        const auto outcome = PresentImage(device, backBuffer, late, Pending.Generated(), keep);

        if (outcome == PresentOutcome::DeviceLost)
        {
            // Drop borrowed references without submitting another copy or
            // rebinding the lost swap chain. The game handles the reset.
            targets.Discard();
            return outcome;
        }

        // A refused Present or a timeout still needs the original scene.
        const bool restored = !keep || (backBuffer && CopySurface(device, SavedRT, backBuffer));
        const bool rebound = targets.Restore(bound ? backBuffer : nullptr);
        if (!restored || !rebound)
        {
            if (!restored) LogOnce(19, "Could not restore the game's back buffer after presentation");
            if (!rebound) LogOnce(20, "Could not restore the game's render targets after presentation");
            return PresentOutcome::Failed;
        }
        return outcome;
    }

    // A draw can present the previous pair before OnBeforePresent has
    // observed the pause. Taking a generated texture can itself stall.
    bool ExpirePair(int64_t start)
    {
        if (!RenderScene::FrameExpired(start, Now().QuadPart, Win32FrameClock::Frequency())) return false;
        ResetPacing();
        FusionFix::bFrameGenerationPresenting = false;
        return true;
    }

    void PresentFrame(IDirect3DDevice9* device, bool late)
    {
        if (ExpirePair(pendingSince)) return;
        if (late && Pending.SkipGenerated())
        {
            // The real frame is already in PresentRT. No generated copy,
            // second flip or history reset for a missed interpolation slot.
            Upscaler::DropGenerated();
            FusionFix::bFrameGenerationPresenting = false;
        }
        if (Pending.Generated())
        {
            const auto result = Upscaler::TakeGenerated(GeneratedRT.texture, pendingSince, false);
            if (result != Upscaler::GeneratedResult::Copied && AbortLostFrame()) return;
            if (ExpirePair(pendingSince)) return;
            if (result != Upscaler::GeneratedResult::Copied)
            {
                if (result == Upscaler::GeneratedResult::Failed)
                    LogOnce(9, "A generated frame could not be taken from the helper: the rendered frame goes alone");
                Pending.SkipGenerated();
                FusionFix::bFrameGenerationPresenting = false;
            }
        }

        IDirect3DSurface9* backBuffer = nullptr;
        auto outcome = PresentOutcome::RetryAtEnd;
        const auto acquire = device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer);
        if (SUCCEEDED(acquire) && backBuffer)
            outcome = ShowWaiting(device, backBuffer, late);
        else if (LostDuringPresentation(acquire))
            outcome = WaitingFailure(Pending.Generated(), late, S_FALSE, S_FALSE, S_FALSE, acquire);
        else LogOnce(0, "The back buffer is not available");
        SAFE_RELEASE(backBuffer);

        Pending.Finish(outcome);
        if (outcome == PresentOutcome::Shown) return;
        if (!late && outcome == PresentOutcome::RetryAtEnd)
        {
            if (!GeneratedAt.QuadPart) FusionFix::bFrameGenerationPresenting = false;
            bRetryAtEnd = true;
        }
        else
        {
            // Never replace another rendered frame with an interpolation
            // while the manual presentation path is failing.
            ResetPacing();
            FusionFix::bFrameGenerationPresenting = false;
            if (outcome == PresentOutcome::DeviceLost)
                ReleaseGpuTiming(true); // Do not issue an end query on a lost device.
            if (outcome != PresentOutcome::Expired)
                targetRetry.Defer(GetTickCount64(),outcome);
        }
    }

    // Whether a waiting frame's time has come: 0 the generated one, 1 the rendered one
    bool IsDue(int which)
    {
        if (nPacing == 0) return Now().QuadPart >= PendingWindow.target;
        const uint32_t target = DueDraws[which];
        const bool predicted = target && DrawsThisFrame >= target;
        if (nPacing != 2 || !bDeferredFlow)
            return target ? predicted : Now().QuadPart >= PendingWindow.target;

        if (!PendingWindow.CheckDraw(DrawsThisFrame, predicted, bBackBufferDrawn)) return false;
        return PendingWindow.Due(Now().QuadPart, predicted);
    }

    // Draw calls of the render thread: the waiting frames go once their time has come, the generated one first
    void CheckPending(IDirect3DDevice9* device)
    {
        if (GetCurrentThreadId() != RenderThread || bInPresent) return;
        // The hooks remain installed after a switch to helper presentation.
        if (mode != Mode::On || bPresentedByHelper || bEndOfFrameOnly) return;
        if (!Cadence.last && !Pending) return;
        ++DrawsThisFrame;
        // Keep two stamps for the helper exchange and one at frame end.
        // Skip the device checks on draws that cannot issue any work.
        auto& f = GpuFrames[GpuSlot];
        if (bGpuRecording && f.evaluate && !f.evaluated) return;
        const bool stamp = bGpuRecording && !f.discard && DrawsThisFrame >= NextCheckpoint &&
            f.count < MaxCheckpoints - (f.evaluated ? 1u : 3u);
        if (!stamp && !Pending) return;
        if (stamp)
        {
            if (DeviceUnavailable()) return;
            NextCheckpoint = DrawsThisFrame + CheckpointEvery;
            if (!Checkpoint(device, DrawsThisFrame)) SuspendGpuTiming();
        }

        // Wait until the hook has consumed the game's Present. If a
        // proxy bypasses it, the rendered image may already be visible.
        if (bSkipPresent || bRetryAtEnd || !Pending) return;
        // The helper wait is queued ahead of this draw. Its GPU duration
        // can exceed the desired gap even when CPU submissions are close.
        if ((f.evaluated && f.presentAfterEvaluate) || IsDue(Pending.Generated() ? 0 : 1))
        {
            if (DeviceUnavailable()) return;
            f.presentAfterEvaluate = false;
            PresentWaiting(device, false);
        }
    }

    // The game's Present, left out after a frame whose frames are presented inside the next one. An inline hook on the
    // runtime's Present itself: a plugin between the game and the device (Script Hook's device proxy, an overlay) can
    // call it through a pointer it kept from before a hook in the vtable, which then never saw the game's Present.
    SafetyHookInline shPresent{};

    // The device may call through to SwapChain::Present. Consume the ID
    // once, on the calling thread, before entering either runtime function.
    struct CameraPresent
    {
        uint64_t id{};
        int64_t start{};
        GpuFrame* measured = nullptr;
        CameraPresent()
        {
            if (bInPresent) return;
            if (GetCurrentThreadId() == RenderThread && Pending.ObserveGamePresent())
            {
                ScheduleRenderedFrame(Now());
                auto& f = GpuFrames[GpuSlot];
                if (bGpuRecording && !f.discard && (nPacing == 2 || f.diagnostics) &&
                    f.count < MaxCheckpoints - 3 && !DeviceUnavailable())
                {
                    // Copy, generation and bridge waits precede this marker.
                    // Keep the frame boundary for estimating the full period.
                    auto* device = RageDirect3DDevice9::GetRuntimeDevice();
                    if (device && Checkpoint(device, DrawsThisFrame))
                    {
                        measured = &f;
                        f.gamePresent = f.count - 1;
                        f.hadGenerated = true;
                    }
                }
            }
            id=Upscaler::TakeCameraPresent();
            if (id) start=Upscaler::TimingStart();
        }
        HRESULT Complete(HRESULT result)
        {
            if (measured && result != D3D_OK) measured->discard = true;
            return result;
        }
        ~CameraPresent()
        {
            if (id) Upscaler::EndCameraPresent(id,start);
        }
    };

    HRESULT __stdcall Present(IDirect3DDevice9* device, const RECT* source, const RECT* destination, HWND window, const RGNDATA* dirty)
    {
        if (bSkipPresent && !bInPresent && GetCurrentThreadId() == RenderThread)
        {
            bSkipPresent = false;
            return D3D_OK;
        }
        CameraPresent cameraPresent;
        return cameraPresent.Complete(shPresent.unsafe_stdcall<HRESULT>(device, source, destination, window, dirty));
    }

    // The same through the swap chain, which the game could present with as well
    SafetyHookInline shSwapChainPresent{};

    HRESULT __stdcall SwapChainPresent(IDirect3DSwapChain9* swapChain, const RECT* source, const RECT* destination, HWND window, const RGNDATA* dirty, DWORD flags)
    {
        if (bSkipPresent && !bInPresent && GetCurrentThreadId() == RenderThread)
        {
            bSkipPresent = false;
            return D3D_OK;
        }
        CameraPresent cameraPresent;
        return cameraPresent.Complete(shSwapChainPresent.unsafe_stdcall<HRESULT>(swapChain, source, destination, window, dirty, flags));
    }

    // The module some code is in, for the log
    std::string ModuleOf(const void* address)
    {
        HMODULE module = nullptr;
        char path[MAX_PATH]{};
        if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<const char*>(address), &module) ||
            !GetModuleFileNameA(module, path, MAX_PATH))
            return "no module";
        return std::filesystem::path(path).filename().string();
    }

    HRESULT(__stdcall* RealDrawPrimitive)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT) = nullptr;
    HRESULT(__stdcall* RealDrawIndexedPrimitive)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT) = nullptr;
    HRESULT(__stdcall* RealDrawPrimitiveUP)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, const void*, UINT) = nullptr;
    HRESULT(__stdcall* RealDrawIndexedPrimitiveUP)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT, UINT, const void*, D3DFORMAT, const void*, UINT) = nullptr;

    HRESULT __stdcall DrawPrimitive(IDirect3DDevice9* device, D3DPRIMITIVETYPE type, UINT start, UINT count)
    {
        CheckPending(device);
        return RealDrawPrimitive(device, type, start, count);
    }

    HRESULT __stdcall DrawIndexedPrimitive(IDirect3DDevice9* device, D3DPRIMITIVETYPE type, INT base, UINT minIndex, UINT vertices, UINT start, UINT count)
    {
        CheckPending(device);
        return RealDrawIndexedPrimitive(device, type, base, minIndex, vertices, start, count);
    }

    HRESULT __stdcall DrawPrimitiveUP(IDirect3DDevice9* device, D3DPRIMITIVETYPE type, UINT count, const void* data, UINT stride)
    {
        CheckPending(device);
        return RealDrawPrimitiveUP(device, type, count, data, stride);
    }

    HRESULT __stdcall DrawIndexedPrimitiveUP(IDirect3DDevice9* device, D3DPRIMITIVETYPE type, UINT minIndex, UINT vertices, UINT count, const void* indices,
        D3DFORMAT format, const void* data, UINT stride)
    {
        CheckPending(device);
        return RealDrawIndexedPrimitiveUP(device, type, minIndex, vertices, count, indices, format, data, stride);
    }

    void InstallPresentHooks(IDirect3DDevice9* device);

    // On the D3D9 runtime's own device, as the render scale's hooks
    void InstallHooks(IDirect3DDevice9* device)
    {
        static void** hooked = nullptr;
        auto vtable = *reinterpret_cast<void***>(device);
        if (vtable == hooked)
            return;
        PatchVTable(vtable, 81, RealDrawPrimitive, &DrawPrimitive);
        PatchVTable(vtable, 82, RealDrawIndexedPrimitive, &DrawIndexedPrimitive);
        PatchVTable(vtable, 83, RealDrawPrimitiveUP, &DrawPrimitiveUP);
        PatchVTable(vtable, 84, RealDrawIndexedPrimitiveUP, &DrawIndexedPrimitiveUP);
        hooked = vtable;
        Log("Draw call hooks installed");
        InstallPresentHooks(device);
    }

    // The game's Present, which a frame presented another way leaves out (bSkipPresent)
    void InstallPresentHooks(IDirect3DDevice9* device)
    {
        auto vtable = *reinterpret_cast<void***>(device);
        if (!shPresent)
        {
            auto target = vtable[17];
            shPresent = safetyhook::create_inline(target, reinterpret_cast<void*>(&Present));
            Log("Present at %p in %s: %s", target, ModuleOf(target).c_str(), shPresent ? "hooked" : "could NOT be hooked, the generated frames go at the frame's end");
            if (!shPresent)
                bDeferredBroken = true;

            IDirect3DSwapChain9* swapChain = nullptr;
            if (SUCCEEDED(device->GetSwapChain(0, &swapChain)) && swapChain)
            {
                auto swapTarget = (*reinterpret_cast<void***>(swapChain))[3];
                shSwapChainPresent = safetyhook::create_inline(swapTarget, reinterpret_cast<void*>(&SwapChainPresent));
                Log("Swap chain Present at %p in %s: %s", swapTarget, ModuleOf(swapTarget).c_str(), shSwapChainPresent ? "hooked" : "not hooked");
                swapChain->Release();
            }
        }
    }

    // The frame generation's settings, at startup and on Ctrl+Shift+F10 (IniReload)
    void ReadSettings(CIniReader& iniReader)
    {
        const auto oldDelay = fDelay;
        const auto oldShowAt = fShowGeneratedAt;
        const auto oldPacing = nPacing;
        const auto oldDeferred = bDeferredSetting;
        const auto oldDebug = nDebug;
        fDelay = std::clamp(IniReload::ReadFinite(iniReader, "ANTIALIASING", "FrameGenerationDelay", 0.5f), 0.0f, 1.0f);
        Upscaler::SetTimingLog(iniReader.ReadInteger("DEBUG", "UpscalerTimingLog", 0) != 0,
            iniReader.ReadInteger("DEBUG","RayTracingRayCounters",0)!=0);
        nDebug = iniReader.ReadInteger("DEBUG", "FrameGenerationDebug", 0) & (Debug::Similarity | Debug::PacingLog | Debug::StagePresent);
        nPacing = std::clamp(iniReader.ReadInteger("ANTIALIASING", "FrameGenerationPacing", 2), 0, 2);
        bDeferredSetting = iniReader.ReadInteger("ANTIALIASING", "FrameGenerationDeferred", 1) != 0;
        bAsyncCompute = iniReader.ReadInteger("ANTIALIASING", "FrameGenerationAsyncCompute", 1) != 0;
        fShowGeneratedAt = std::clamp(IniReload::ReadFinite(iniReader, "ANTIALIASING", "FrameGenerationShowGeneratedAt", 0.2f), 0.0f, 0.9f);
        auto helperPresent = std::clamp(iniReader.ReadInteger("ANTIALIASING", "HelperPresent", 1), 0, 2);
        bHelperPresent = helperPresent != 0;
        bAmdPacing = helperPresent == 1;
        if (oldDelay != fDelay || oldShowAt != fShowGeneratedAt || oldPacing != nPacing || oldDeferred != bDeferredSetting)
            ResetPacingTargets();
        else if ((oldDebug ^ nDebug) & Debug::PacingLog)
        {
            Stats = {};
            GpuStats = {};
        }
        Log("Frame generation settings: delay %.2f, pacing %d, deferred %d (generated frame at %.2f), compute queue %d, debug %d, helper presents %d", fDelay, nPacing,
            int(bDeferredSetting), fShowGeneratedAt, int(bAsyncCompute), nDebug, bAmdPacing ? 1 : bHelperPresent ? 2 : 0);
    }

    // DLSS-IV, another DLSS and FSR for the game, records the D3D9 calls of the render thread and replays them on a thread
    // of its own 300 presents in: the copies for the helper then ran ahead of the frame they copy, and every generated
    // frame was a copy of the frame before
    bool IsDlssIvLoaded()
    {
        static bool loaded = false;
        static ULONGLONG checked = 0;
        if (!loaded && GetTickCount64() - checked > 2000)
        {
            checked = GetTickCount64();
            loaded = GetModuleHandleW(L"DLSS-IV.asi") != nullptr;
            if (loaded)
                Log("DLSS-IV.asi is loaded: no frame generation while it is (it replays the game's D3D9 calls on a thread of its own)");
        }
        return loaded;
    }

    // The menu's choice, while the frame generation can run
    void UpdateMode()
    {
        static auto pref = FusionFixSettings.GetRef("PREF_FRAME_GENERATION");
        auto previous = mode;
        bool on = !bLocalPresentation && pref && pref->get() != 0 && Upscaler::IsFrameGenerationAvailable() && !IsDlssIvLoaded();
        mode = !on ? Mode::Off : (GetDebugView() & DebugView::ShowGenerated) ? Mode::ShowGenerated : Mode::On;
        if (mode != previous)
        {
            Log("Frame generation: %s", mode == Mode::Off ? "off" : mode == Mode::ShowGenerated ? "showing the generated frames" : "on");
            // A fresh start for the pacing
            ResetPacing();
        }
    }

    bool IsMenuActive()
    {
        return CMenuManager::m_MenuActive && *CMenuManager::m_MenuActive;
    }

    // Use the copy already made for Generate whenever possible.
    void SharpenRendered(IDirect3DDevice9* device, IDirect3DSurface9* backBuffer, bool hudLess)
    {
        const auto& mask = hudLess && HudLessFrame == FrameNumber ? HudLessRT : PresentRT;
        if (!SharpenFrame(device, PresentRT, backBuffer, mask, HDROutput::DisplayPaperWhiteNits()))
            LogOnce(7, "The frame could not be sharpened");
    }

    void SharpenBackBuffer(IDirect3DDevice9* device, bool hudLess)
    {
        IDirect3DSurface9* backBuffer = nullptr;
        if (FAILED(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer)) || !backBuffer)
            return;
        D3DSURFACE_DESC desc{};
        if (SUCCEEDED(backBuffer->GetDesc(&desc)) && CreateTargets(device, desc, Targets::Present) &&
            CopySurface(device, backBuffer, PresentRT.surface))
            SharpenRendered(device, backBuffer, hudLess);
        backBuffer->Release();
    }

    bool WantsHelperPresentation()
    {
        return !bLocalPresentation && bHelperPresent && !bHelperPresentBroken && Upscaler::SupportsHelperPresentation();
    }

    bool IsHelperPresenting()
    {
        return WantsHelperPresentation() && bGameWindowed && Upscaler::IsPresentReady();
    }

    // HelperPresent: the finished frame copied for the helper, which presents it, with generate the generated frame before
    // it too, from the frame before the HUD (hudLess: captured this frame); the game's Present is left out
    bool PresentThroughHelper(IDirect3DDevice9* device, bool generate, bool entering)
    {
        // The window and the mode the helper presents for, also before the presentation is set up: Evaluate asks for it
        IDirect3DSwapChain9* swapChain = nullptr;
        D3DPRESENT_PARAMETERS pp{};
        if (FAILED(device->GetSwapChain(0, &swapChain)) || !swapChain || FAILED(swapChain->GetPresentParameters(&pp)))
        {
            SAFE_RELEASE(swapChain);
            return false;
        }
        swapChain->Release();
        GameWindow = pp.hDeviceWindow ? pp.hDeviceWindow : gWnd;
        bGameWindowed = pp.Windowed != FALSE;
        GameSyncInterval = pp.PresentationInterval == D3DPRESENT_INTERVAL_IMMEDIATE ? 0 :
            pp.PresentationInterval == D3DPRESENT_INTERVAL_TWO ? 2 : pp.PresentationInterval == D3DPRESENT_INTERVAL_THREE ? 3 :
            pp.PresentationInterval == D3DPRESENT_INTERVAL_FOUR ? 4 : 1;
        if (!bGameWindowed || !Upscaler::IsPresentReady())
            return false;
        // Decide from the current swap chain, including the first frame
        // back from exclusive fullscreen. A pending manual pair is stale.
        if (entering) ResetPacing();

        // The game's Present after the last frame should have been left out: it went another way, and both were shown
        if (bSkipPresent)
        {
            bSkipPresent = false;
            bHelperPresentBroken = true;
            Log("The game's Present did not come through the device's Present: the game presents again");
            return false;
        }

        RenderThread = GetCurrentThreadId();
        InstallPresentHooks(device);
        if (!shPresent)
        {
            bHelperPresentBroken = true;
            return false;
        }

        IDirect3DSurface9* backBuffer = nullptr;
        if (FAILED(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer)) || !backBuffer)
            return false;
        D3DSURFACE_DESC desc{};
        if (FAILED(backBuffer->GetDesc(&desc)))
        {
            backBuffer->Release();
            return false;
        }
        // DXVK exposes the back buffer through the same interop interface
        // as a texture. Staging is still needed for a conversion or resolve.
        using Result = Upscaler::PresentResult;
        bool requested = false;
        auto post = [&](IDirect3DResource9* frame)
        {
            auto* hud = generate && HudLessRT && HudLessFrame == FrameNumber ? HudLessRT.texture : nullptr;
            return Upscaler::PostPresent(frame, hud, GameSyncInterval,
                hud ? HDROutput::CapturePeakNits() : 0.0f, fDelay, requested);
        };
        auto result = (nDebug & Debug::StagePresent) || desc.MultiSampleType != D3DMULTISAMPLE_NONE
            ? Result::NeedsCopy : post(backBuffer);
        const bool direct = result == Result::Posted;
        if (result == Result::NeedsCopy && CreateTargets(device, desc, Targets::Present) &&
            CopySurface(device, backBuffer, PresentRT.surface))
            result = post(PresentRT.texture);
        backBuffer->Release();
        if (result != Result::Posted)
        {
            LogOnce(10, "A frame could not be handed to the helper to present: the game presents it");
            return false;
        }
        ReleaseManualTargets(!direct);
        static int previousPath = -1;
        if (previousPath != int(direct))
        {
            Log("Helper presentation requested at %ux%u, interval %u, %s", desc.Width, desc.Height, GameSyncInterval,
                direct ? "direct DXVK back buffer" : "staged D3D9 copy");
            previousPath = int(direct);
        }
        if (requested) LogOnce(13, "First interpolated frame requested for helper presentation");
        FusionFix::bFrameGenerationPresenting = requested;
        bSkipPresent = true;
        return true;
    }

    // Render thread, after the frame is finished
    void OnBeforePresent()
    {
        ++FrameNumber;
        if (resetAfterDeviceLoss.exchange(false)) ResetPacing();
        UpdateMode();
        bool hudLess = bHudLessCaptured && HudLessFrame == FrameNumber && HudLessRT;
        bHudLessCaptured = false;
        bool sharpen = bSharpenDeferred;
        bSharpenDeferred = false;
        FusionFix::bFrameGenerationPresenting = false;

        auto device = RageDirect3DDevice9::GetRuntimeDevice();
        if (!device)
            return;
        // While the device is reset the targets go (onBeforeReset) and none may be made: the frame goes as it is, and the
        // waiting frames, which were in the targets, with them
        if (AbortLostFrame()) return;
        if (!(nDebug & Debug::Similarity) && (SmallRT || SmallMemory || comparisonFailedAt))
            ReleaseComparison();
        if (hudLess && !HDROutput::CaptureMatchesDisplay())
        {
            hudLess = false;
            LogOnce(14, "Could not match pre-HUD color processing, skipping frame generation");
        }
        static bool wasHelper = false;
        // Keep probing the window on supported bridges until presentation
        // is ready. The first handover drops any pending manual pair.
        if (WantsHelperPresentation())
        {
            bool generate = mode != Mode::Off && hudLess && Upscaler::IsFrameGenerationReady() && !IsMenuActive();
            bPresentedByHelper = PresentThroughHelper(device, generate, !wasHelper);
            if (!bPresentedByHelper && AbortLostFrame()) return;
            if (bPresentedByHelper)
            {
                wasHelper = true;
                ReleaseGpuTiming();
                // Sharpened by the post processing as without the frame generation (DefersSharpening)
                if (sharpen)
                    LogOnce(11, "The frame was left unsharpened for the frame generation while the helper presents it");
                return;
            }
        }
        if (wasHelper)
        {
            ResetPacing();
            wasHelper = false;
        }
        if (mode == Mode::Off)
        {
            ReleaseGpuTiming();
            if (sharpen)
                SharpenBackBuffer(device, hudLess);
            ReleaseManualTargets(false);
            return;
        }

        RenderThread = GetCurrentThreadId();
        // Menu draws and frames without a prepared pair cannot predict
        // either the interval or the draw count after interpolation resumes.
        const bool eligible = hudLess && Upscaler::IsFrameGenerationReady() && !IsMenuActive() && !WaitingForTargets();
        if (eligible || Pending)
        {
            const auto now = Now();
            const bool running = Cadence.last != 0;
            Cadence.Advance(now.QuadPart, Win32FrameClock::Frequency());
            // Never replay a stale pair after a long pause, even if the
            // first returning frame is the menu itself.
            if (running && Cadence.milliseconds == 0.0) ResetPacing(eligible ? now.QuadPart : 0);
        }
        if (eligible && Cadence.milliseconds > 0.0 && DrawsThisFrame > 100)
            DrawsEma = DrawsEma > 0.0 ? DrawsEma + (DrawsThisFrame - DrawsEma) * 0.1 : DrawsThisFrame;
        if (!eligible) ReleaseGpuTiming();

        // The game's Present after the last frame should have been left out: it went another way, and the frames would be
        // shown out of order
        if (bSkipPresent)
        {
            // Never replay the old pair over a frame the game showed.
            ResetPacing();
            bDeferredBroken = true;
            auto vtable = *reinterpret_cast<void***>(device);
            Log("The game's Present did not come through the device's Present (the device's vtable has it at %p in %s now): the generated frames go at the frame's end again",
                vtable[17], ModuleOf(vtable[17]).c_str());
        }

        // The previous real image must precede the new one.
        bRetryAtEnd = false;
        if (Pending)
        {
            // The late copy and flip belong to this pair. Bound their cost
            // by two stamps at the same draw so it cannot bias earlier draws.
            const auto& f = GpuFrames[GpuSlot];
            if (bGpuRecording && !f.discard && f.count < MaxCheckpoints - 1 &&
                !Checkpoint(device, DrawsThisFrame)) SuspendGpuTiming();
            PresentWaiting(device, true);
            if (AbortLostFrame()) return;
        }
        if (eligible) NextGpuFrame(device);
        DrawsThisFrame = 0;
        bBackBufferDrawn = false;

        // Finish the previous pair before invalidating its generated texture.
        // Taking a deferred frame can itself suspend generation.
        if (!eligible || !Upscaler::IsFrameGenerationReady() || WaitingForTargets())
        {
            if (Cadence.last) ResetPacing();
            else Upscaler::ResetGenerationHistory();
            if (sharpen)
                SharpenBackBuffer(device, hudLess);
            return;
        }
        bool pacing = mode == Mode::On;
        if (pacing)
        {
            InstallHooks(device);

            static bool logged = false;
            IDirect3DSwapChain9* swapChain = nullptr;
            D3DPRESENT_PARAMETERS pp{};
            if (!logged && SUCCEEDED(device->GetSwapChain(0, &swapChain)) && swapChain && SUCCEEDED(swapChain->GetPresentParameters(&pp)))
            {
                Log("Swap chain: %ux%u format %d, %u back buffers, swap effect %d, flags %08x, interval %08x, windowed %d, auto depth %d (format %d)",
                    pp.BackBufferWidth, pp.BackBufferHeight, pp.BackBufferFormat, pp.BackBufferCount, pp.SwapEffect, pp.Flags,
                    pp.PresentationInterval, pp.Windowed, pp.EnableAutoDepthStencil, pp.AutoDepthStencilFormat);
                logged = true;
            }
            SAFE_RELEASE(swapChain);
        }

        IDirect3DSurface9* backBuffer = nullptr;
        if (FAILED(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer)) || !backBuffer)
        {
            Upscaler::ResetGenerationHistory();
            LogOnce(0, "The back buffer is not available");
            return;
        }

        D3DSURFACE_DESC desc{};
        const bool described = SUCCEEDED(backBuffer->GetDesc(&desc));
        if (!described || !CreateTargets(device, desc, Targets::ManualGeneration) || HudLessFrame != FrameNumber)
        {
            Upscaler::ResetGenerationHistory();
            LogOnce(1, "Frame generation targets unavailable or resized after HUD capture");
            if (described && sharpen && CreateTargets(device, desc, Targets::Present) && CopySurface(device, backBuffer, PresentRT.surface))
                SharpenRendered(device, backBuffer, hudLess);
            backBuffer->Release();
            return;
        }

        // Deferred presentation takes the generated surface in the next frame.
        const bool compare = (nDebug & Debug::Similarity) && !PostFxPass::PassTargetCoolingDown(comparisonFailedAt);
        const bool deferred = pacing && bDeferredSetting && !bDeferredBroken && !bEndOfFrameOnly && !compare;
        // The GPU timeline has already started. Charge the back-buffer copy,
        // DXVK flush and Generate submission to this first interval too.
        // The previous pair, including any late Present, has drained above.
        if (deferred) SchedulePresent(Now(), fShowGeneratedAt);
        Profile(device, Upscaler::ProfilePart::FrameGeneration, true);
        Profile(device, Upscaler::ProfilePart::FrameGenerationCopies, true);
        const bool copied = CopySurface(device, backBuffer, PresentRT.surface);
        Profile(device, Upscaler::ProfilePart::FrameGenerationCopies, false);

        if (copied)
        {
            Profile(device, Upscaler::ProfilePart::FrameGenerationGenerate, true);
            const bool showReset = mode == Mode::ShowGenerated;
            // Cadence measures finished frames. Age the pair from Evaluate
            // so HUD work and a late copy share the same expiry window.
            int64_t pairStart = 0;
            const bool posted = Upscaler::PostGenerate(PresentRT.texture, HudLessRT.texture,
                HDROutput::CapturePeakNits(), showReset, pairStart);
            // Seed the helper after a cut, but only fetch a frame we can
            // show or compare. Keep the immediate copy adjacent to the post
            // so DXVK can skip a second flush.
            const bool paced = posted && pacing && !Upscaler::WasGenerateReset() && Cadence.milliseconds > 0.0;
            const bool show = paced || showReset;
            const bool measurePair = compare && comparison.Consecutive(FrameNumber) && !Upscaler::WasGenerateReset();
            const bool take = posted && !deferred && (show || measurePair);
            const auto result = take ? Upscaler::TakeGenerated(GeneratedRT.texture, pairStart, true)
                                     : Upscaler::GeneratedResult::Skipped;
            // The previous pair has drained and NextGpuFrame already opened
            // the next timeline. A cut can arrive well inside the 250 ms
            // window. Keep this frame as the helper seed and clock origin.
            if (posted && pacing && Upscaler::WasGenerateReset())
                ResetPacingPredictions(Cadence.last);
            const bool taken = result == Upscaler::GeneratedResult::Copied;
            bool fresh = !paced || !ExpirePair(pairStart);
            const bool waiting = deferred && paced && fresh;
            if (!waiting && !take) Upscaler::DropGenerated();
            Profile(device, Upscaler::ProfilePart::FrameGenerationGenerate, false);

            if (!posted || result == Upscaler::GeneratedResult::Failed)
            {
                if (AbortLostFrame())
                {
                    Profile(device, Upscaler::ProfilePart::FrameGeneration, false);
                    backBuffer->Release();
                    return;
                }
                LogOnce(2, "Generate failed, see GTAIV.EFLC.FusionFix.Upscaler.log and GTAIV.EFLC.FusionFix.UpscalerHelper.log");
            }
            if (fresh && posted && compare && result != Upscaler::GeneratedResult::Failed)
            {
                if (!CompareGenerated(device, measurePair && taken && !Upscaler::WasGenerateReset()))
                {
                    comparison.Reset();
                    comparisonFailedAt = PostFxPass::PassTargetFailureTime();
                    LogOnce(17, "Frame comparison readback failed, retrying in two seconds");
                }
                // A blocking readback can age the pair even on failure.
                if (paced) fresh = !ExpirePair(pairStart);
            }

            Profile(device, Upscaler::ProfilePart::FrameGenerationShow, true);
            const auto paperWhite = HDROutput::DisplayPaperWhiteNits();
            bool shown = false;
            if (taken && show && fresh)
            {
                shown = FillFrameBuffer(device, backBuffer, true, sharpen, HudLessRT, paperWhite);
                if (!shown) LogOnce(12, "Generated frame copy failed, showing the rendered frame once");
            }
            // An immediate copy can stall too. The game will present
            // this buffer, so put the saved real frame back on expiry.
            if (shown && paced && ExpirePair(pairStart))
            {
                shown = false;
                if (!FillFrameBuffer(device, backBuffer, false, sharpen, HudLessRT, paperWhite))
                {
                    targetRetry.Defer(GetTickCount64());
                    LogOnce(18, "Could not restore the rendered frame after a stalled interpolation");
                }
            }
            else if (!waiting && !shown && sharpen)
                SharpenRendered(device, backBuffer, hudLess);

            // The rendered frame waits only if its partner was put in the
            // back buffer or will be taken during the next frame.
            if (waiting || (paced && shown))
            {
                bPendingSharpen = sharpen;
                bMaskInGenerated = false;
                PendingPaperWhite = paperWhite;
                PendingFrame = FrameNumber;
                pendingSince = pairStart;
                Pending.Begin(waiting);
                if (bDeferredFlow != waiting)
                {
                    bDeferredFlow = waiting;
                    ResetPacingTargets();
                }
                else UpdateDrawThresholds();
                LogFlow(waiting);
                FusionFix::bFrameGenerationPresenting = true;
                if (waiting)
                {
                    GeneratedAt = {};
                    bSkipPresent = true;
                }
                else
                {
                    // Retain a fallback for proxies bypassing both hooks.
                    // The first observed Present starts the actual interval.
                    ScheduleRenderedFrame(Now());
                }
            }
            Profile(device, Upscaler::ProfilePart::FrameGenerationShow, false);
        }
        else
        {
            Upscaler::ResetGenerationHistory();
            // Sharpening needs the same failed copy. Leave the rendered
            // image intact and stop preparing pairs during the retry delay.
            targetRetry.Defer(GetTickCount64());
            LogOnce(3, "Frame generation back buffer copy unavailable, retrying in two seconds");
        }
        Profile(device, Upscaler::ProfilePart::FrameGeneration, false);

        backBuffer->Release();
    }

    // Place checkpoints outside the entire exchange. No D3D9 commands
    // may intervene between input submission and the DXVK output copy.
    void StartEvaluateTiming()
    {
        if (!bGpuRecording || bInPresent || GetCurrentThreadId() != RenderThread) return;
        auto& f = GpuFrames[GpuSlot];
        // Both flows have a rendered draw to predict across the exchange.
        // Only deferred GPU pacing can split a pair around it.
        if (nPacing != 2 && !(f.diagnostics && (nDebug & Debug::PacingLog))) return;
        if (f.discard || f.evaluate || f.count > MaxCheckpoints - 3 || DeviceUnavailable()) return;
        auto* device = RageDirect3DDevice9::GetRuntimeDevice();
        if (!device) return;
        const bool split = bDeferredFlow && nPacing == 2 && Pending && !bSkipPresent && !bRetryAtEnd && !bEndOfFrameOnly &&
            EvaluateInterval.CanSplitPair(fShowGeneratedAt, fDelay);
        if (split && Pending.Generated()) PresentWaiting(device, false);
        if (!bGpuRecording || f.discard || DeviceUnavailable()) return;
        f.evaluate = f.count;
        if (!Checkpoint(device, DrawsThisFrame)) return SuspendGpuTiming();
        f.presentAfterEvaluate = split && EvaluateInterval.ReachesRenderedWindow(fShowGeneratedAt, fDelay) &&
            Pending && !Pending.Generated() && GeneratedAt.QuadPart && !bRetryAtEnd;
    }
}

export namespace FrameGeneration
{
    bool BeforeEvaluate()
    {
        StartEvaluateTiming();
        // A draw or the split flip can fail after the host selected the
        // inputs. Keep the SDK context but skip preparing an unusable pair.
        return !WaitingForTargets() && !DeviceUnavailable();
    }

    void AfterEvaluate(bool success)
    {
        if (!bGpuRecording || GetCurrentThreadId() != RenderThread) return;
        auto& f = GpuFrames[GpuSlot];
        if (!f.evaluate || f.evaluated) return;
        if (!success || f.discard || f.count != f.evaluate + 1 || f.draws[f.evaluate] != DrawsThisFrame ||
            DeviceUnavailable())
        {
            f.evaluate = 0;
            f.presentAfterEvaluate = false;
            return;
        }
        auto* device = RageDirect3DDevice9::GetRuntimeDevice();
        if (!device || !Checkpoint(device, DrawsThisFrame)) return SuspendGpuTiming();
        f.evaluated = true;
    }

    // Frames being presented from inside a draw call of the render thread (CheckPending): their draws are not the game's
    bool PresentingInDraw()
    {
        return bInPresent;
    }

    // A second scene before Present replaces the first. Never combine
    // motion from either one with a pre-HUD image from the other.
    void BeginScene()
    {
        Upscaler::DiscardFramePreparation();
        bHudLessCaptured = false;
        bSharpenDeferred = false;
    }

    // A previous helper window can remain valid until its copies retire.
    // Stop posting immediately when the scene no longer uses an upscaler.
    void SetLocalPresentation(bool local)
    {
        if (bLocalPresentation == local) return;
        bLocalPresentation = local;
        UpdateMode();
    }

    // Evaluate prepares the frame generation
    bool IsEnabled()
    {
        return mode != Mode::Off;
    }

    bool TraceObjectMotion()
    {
        return IsEnabled() && (nDebug & Debug::PacingLog);
    }

    // The frame before the HUD will be captured: tells Evaluate, which comes earlier in the frame
    bool UsesHudLess()
    {
        // Keep the SDK context across menus, but skip Prepare and the
        // full-size colour copy when this frame cannot be interpolated.
        return mode != Mode::Off && !IsMenuActive() && !WaitingForTargets() && HDROutput::CaptureReady();
    }

    // HelperPresent: the window the helper presents over, null while it does not
    HWND HelperPresentWindow()
    {
        return WantsHelperPresentation() && bGameWindowed ? GameWindow : nullptr;
    }

    // HelperPresent 1: AMD's swap chain paces the frames the helper generates
    bool UsesAmdPacing()
    {
        return bAmdPacing;
    }

    // The helper generates on its compute queue, beside the game's next frame
    bool UsesAsyncCompute()
    {
        return bAsyncCompute;
    }

    // The post processing's sharpening, for the frames as they are shown
    void SetSharpener(Sharpener sharpener)
    {
        Sharpen = sharpener;
    }

    // Render thread, once a frame as the post processing would sharpen it: true when the frame generation takes the frame
    // unsharpened and sharpens the frames it shows, the rendered and the generated one. Sharpened before it, the frame
    // generation moves a sharpened shadow under a moving car with the ground, and the shadow is shown twice.
    bool DefersSharpening()
    {
        // Not while the helper presents: it shows the generated frames itself, unsharpened
        bSharpenDeferred = Sharpen && UsesHudLess() && Upscaler::IsFrameGenerationReady() && !IsHelperPresenting();
        return bSharpenDeferred;
    }

    // Render thread, as the post processing begins to draw the frame into the back buffer
    void OnPostProcessing()
    {
        bBackBufferDrawn = true;
        bHudLessCaptured = false;
    }

    // Render thread, right after the post processing: the back buffer holds the scene without the HUD
    void CaptureHudLess(IDirect3DDevice9* device, IDirect3DSurface9* backBuffer, const D3DSURFACE_DESC& desc)
    {
        if (!UsesHudLess() || !Upscaler::IsFrameGenerationReady() || !device || !backBuffer || DeviceUnavailable())
            return;

        if (!CreateTargets(device, desc, Targets::Capture))
            return;
        // A late rendered frame still needs its own HUD mask. Once its
        // generated partner has gone, that texture is free for this capture.
        // Rotate before drawing because the draw can trigger a waiting Present.
        if (Pending && !Pending.Generated() && bPendingSharpen && !bMaskInGenerated &&
            HudLessFrame == PendingFrame && GeneratedRT)
        {
            HudLessRT.Swap(GeneratedRT);
            bMaskInGenerated = true;
        }
        // While both frames are pending no target is free. Never sample
        // a mask while writing the next capture into it.
        HudLessFrame = 0;
        bHudLessCaptured = HDROutput::CaptureBeforeHud(device, backBuffer, HudLessRT);
        if (bHudLessCaptured) HudLessFrame = FrameNumber + 1;
        else LogOnce(4, "The frame before the HUD could not be captured");
    }
}

class FrameGenerationModule
{
public:
    FrameGenerationModule()
    {
        FusionFix::onInitEventAsync() += []()
        {
            CIniReader iniReader("");
            ReadSettings(iniReader);
            IniReload::Add([](CIniReader& reader) { ReadSettings(reader); });

            // Offered once the helper found AMD's frame generation library, and not with DLSS-IV. The choice comes back
            // with them: the cfg keeps it.
            FusionFixSettings.SetAvailability("PREF_FRAME_GENERATION", [](int32_t value) -> bool
            {
                return value == 0 || (Upscaler::IsFrameGenerationAvailable() && !IsDlssIvLoaded());
            });
            static auto refreshAvailability = []()
            {
                static uint32_t generation = UINT32_MAX;
                if (generation != Upscaler::Generation())
                {
                    generation = Upscaler::Generation();
                    FusionFixSettings.RefreshAvailability("PREF_FRAME_GENERATION");
                }
            };
            FusionFix::onGameProcessEvent() += []() { refreshAvailability(); };
            FusionFix::onMenuDrawingEvent() += []() { refreshAvailability(); };

            FusionFix::onBeforePresent() += []()
            {
                auto start = Upscaler::TimingStart();
                if (Upscaler::HasCameraPresent() && !shPresent)
                    if (auto* device=rage::grcDevice::GetD3DDevice()) InstallPresentHooks(device);
                bPresentedByHelper = false;
                OnBeforePresent();
                Upscaler::MarkCameraReady(bPresentedByHelper || bSkipPresent);
                if (!bPresentedByHelper)
                    Upscaler::PresentedByGame();
                if (mode != Mode::Off)
                    Upscaler::TimingAdd(Upscaler::TimingPart::FrameGenerationEnd, start);
            };

            FusionFix::onBeforeReset() += []()
            {
                ReleaseTargets(true);
            };
        };
    }
} FrameGenerationModule;
