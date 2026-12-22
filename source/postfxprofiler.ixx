module;

#include <common.hxx>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include "FusionLog.hpp"
#include "renderer/gpu_profile.hpp"

export module postfxprofiler;

import common;
import comvars;
import cpuscopes;
import drawcapture;

#ifndef SAFE_RELEASE
#define SAFE_RELEASE(p) { if (p) { (p)->Release(); (p)=NULL; } }
#endif

namespace PostFxProfiler
{
    // PostFxProfiler in the ini, live: Ctrl+Shift+F10 turns it on and off in game. Off, no query is made.
    export inline bool bEnabled = false;

    // The debug server's requests (DebugServer "profiler"): while any is waiting the profiler runs whatever the ini
    // says, its first block starting afresh, and as the last one ends it is as the ini had it. Each block written is
    // kept (LastBlock) for them: its rows (name, depth in the tree, -1 for the frame, milliseconds per frame) and how
    // many frames it averages, numbered from 1.
    export inline std::atomic<int> nRemoteRequests = 0;
    export inline std::atomic<bool> bRemoteReset = false;   // set by a request: the next frame starts a block afresh, then false
    // draws and primitives: the device draws a frame made in it (its passes' included, the game's own sections
    // without FusionFix's inside them), and their primitives
    export struct ProfilerRow { std::string name; int depth; double ms; double draws = 0.0; double primitives = 0.0; };
    static std::mutex lastBlockMutex;
    static std::vector<ProfilerRow> lastBlockRows;
    static int nLastBlockFrames = 0;
    static std::atomic<uint32_t> nBlocksWritten = 0;

    export uint32_t BlocksWritten()
    {
        return nBlocksWritten;
    }

    export uint32_t LastBlock(std::vector<ProfilerRow>& rows, int& frames)
    {
        std::lock_guard lock(lastBlockMutex);
        rows = lastBlockRows;
        frames = nLastBlockFrames;
        return nBlocksWritten;
    }

    // PostFxProfiler: GPU time of FusionFix's passes, from timestamp queries. Each frame's queries
    // are read kProfilerFrames frames later, without waiting on the GPU, and every 120 frames the
    // averages in milliseconds per frame are written to GTAIV.EFLC.FusionFix.PostFx.log next to the plugin.
    // The sections form a tree: an effect and the passes it is made of, each pass inside its
    // effect's time. What of a section its passes leave is shown as "other": in the lighting phase
    // that is the game's lights with their local contact shadows, and the light shafts. A section
    // can be entered more than once a frame, as the water is, and its times add up. The GGX
    // highlights, the sky reflection's BRDF and the rain's rings on the water are a few
    // instructions more in the game's own lighting and water shaders: they show in the lighting
    // phase's lamps, sun and water, not as sections of their own. The lighting phase's game part is
    // split by where the game is (SetLightingStage): its sun and ambient once FusionFix's passes are
    // done, its lamps from the first light of the light loop, its shafts from the shaft loop.
    // A frame runs from one post processing to the next. Off, no query is made.
    export enum ProfilerSection
    {
        kProfLighting,
            kProfAO, kProfAODepth, kProfAOMain, kProfAOTemporal, kProfAOBlur, kProfAOApply,
            kProfSSR, kProfSSRTrace, kProfSSRFill, kProfSSRResolve, kProfSSRDenoise, kProfSSRTemporal, kProfSSRDebug,
            kProfContact, kProfContactMarch, kProfContactUpsample, kProfContactDenoise, kProfContactTemporal,
            kProfGI, kProfGIMarch, kProfGIDenoise, kProfGITemporal, kProfGIUpsample,
            kProfLightSun, kProfLightLocal, kProfLightShafts, kProfGlints,
        kProfGpuGrass,
        kProfDepthCopy,
        kProfHiZ,
        kProfMotion,
        kProfWetGround, kProfWetGroundCopies, kProfWetGroundPass,
        kProfWaterAll, kProfWaterGame, kProfWater,
        kProfCloudReflection, kProfCloudReflectionMap, kProfCloudReflectionWater,
        kProfFogPass,
            kProfClouds, kProfCloudsSkyRef, kProfCloudsDXR, kProfCloudsMarch, kProfCloudsLight, kProfCloudsResolve, kProfCloudsComposite,
            kProfSkin, kProfSkinLight, kProfSkinScatter, kProfSkinFinal,
            kProfFog,
        kProfResolve,
            kProfResolveReactive, kProfResolveUpscale,
        kProfPost,
            kProfPostTAA, kProfPostStipple, kProfPostDOF, kProfPostSunShafts, kProfPostGame, kProfPostAA, kProfPostSharpen,
        kProfDisplayOutput,
        kProfFrameGeneration,
            kProfFrameGenerationCopies, kProfFrameGenerationGenerate, kProfFrameGenerationShow,
        kProfFrameGenerationPresent,
        kProfSections
    };
    struct ProfilerSectionInfo { const char* name; int parent; };
    static constexpr ProfilerSectionInfo kProfilerSectionInfo[] =
    {
        { "lighting phase", -1 },
            { "ambient occlusion", kProfLighting }, { "depth and its mips", kProfAO }, { "occlusion", kProfAO },
            { "accumulation", kProfAO }, { "blur", kProfAO }, { "into the G-buffer", kProfAO },
            { "SSR", kProfLighting }, { "march", kProfSSR }, { "fill of misses", kProfSSR }, { "resolve", kProfSSR },
            { "smoothing", kProfSSR }, { "accumulation", kProfSSR }, { "debug view", kProfSSR },
            { "contact shadows", kProfLighting }, { "march", kProfContact }, { "upsample", kProfContact },
            { "smoothing", kProfContact }, { "accumulation", kProfContact },
            { "indirect light", kProfLighting }, { "march", kProfGI }, { "smoothing", kProfGI },
            { "accumulation", kProfGI }, { "upsample", kProfGI },
            { "the game's sun and ambient", kProfLighting }, { "the game's lamps and headlights", kProfLighting },
            { "the game's light shafts", kProfLighting }, { "headlight glints", kProfLightShafts },
        { "GPU grass into the G-buffer", -1 },
        { "depth copy at the G-buffer's end", -1 },
        { "Hi-Z for occlusion culling", -1 },
        { "motion vectors (temporal AA, upscaling)", -1 },
        { "wet ground", -1 }, { "copies of the G-buffer", kProfWetGround }, { "wet pass", kProfWetGround },
        { "water", -1 }, { "the game's water", kProfWaterAll }, { "SSR on the water", kProfWaterAll },
        { "clouds in reflections", -1 }, { "the reflection map", kProfCloudReflection }, { "the water's reflection", kProfCloudReflection },
        { "fog pass", -1 },
            { "volumetric clouds", kProfFogPass }, { "sky brightness", kProfClouds }, { "DXR cloud map", kProfClouds }, { "march", kProfClouds },
            { "light", kProfClouds }, { "accumulation", kProfClouds }, { "into the scene", kProfClouds },
            { "skin scattering", kProfFogPass }, { "light on skin", kProfSkin }, { "scatter", kProfSkin },
            { "final", kProfSkin },
            { "the game's fog", kProfFogPass },
        { "temporal AA / upscaling", -1 },
            { "reactive mask", kProfResolve }, { "DLSS / FSR, copies and wait included", kProfResolve },
        { "post processing", -1 },
            { "temporal AA", kProfPost }, { "stipple filter", kProfPost }, { "depth of field", kProfPost },
            { "sun shafts", kProfPost }, { "the game's post processing", kProfPost }, { "FXAA / SMAA", kProfPost },
            { "sharpening", kProfPost },
        { "Display output", -1 },
        { "frame generation", -1 },
            { "frame made ready for it", kProfFrameGeneration }, { "generation (with its wait unless deferred)", kProfFrameGeneration },
            { "generated frame into the back buffer", kProfFrameGeneration },
        { "frames presented inside the next frame", -1 },
    };
    static_assert(std::size(kProfilerSectionInfo) == kProfSections);
    // The game's own passes, between FusionFix's top level sections, are timed by the render target the
    // game has locked (grcTextureFactoryPC::LockRenderTarget, index 0): shadow maps, the G-buffer, the
    // reflection maps and so on, each a section of its own after kProfSections, named by the target as
    // the game first locks it. kProfTargetScreen stands for what the game draws with no target locked.
    static constexpr int kProfilerTargets = 64;
    static constexpr int kProfTargetScreen = kProfSections;
    static constexpr int kProfAll = kProfSections + kProfilerTargets;
    static constexpr int kProfilerFrames = 4;
    static constexpr int kProfilerAverage = 120;
    static constexpr int kProfilerStamps = 512; // timestamps a frame, two per section entered
    struct ProfilerFrame
    {
        IDirect3DQuery9* disjoint = nullptr;
        IDirect3DQuery9* freq = nullptr;
        IDirect3DQuery9* start = nullptr;
        IDirect3DQuery9* stop = nullptr;
        // Made as they are first needed, and kept for the frames after
        IDirect3DQuery9* stamps[kProfilerStamps] = {};
        RenderScene::GpuProfileMark marks[kProfilerStamps] = {};
        RenderScene::GpuProfileFrame<kProfAll> counters;
        int count = 0;
        bool issued = false;
    };
    static ProfilerFrame profilerFrames[kProfilerFrames];
    static int nProfilerFrame = -1;
    static RenderScene::GpuProfileBlock<kProfAll> block;
    static std::string profilerTargetNames[kProfilerTargets] = { "no target locked (the screen)" };
    static int nProfilerTargets = 1;
    // Keys point into the fixed name array, never into game-owned targets.
    // Each name is immutable until the query ring and the map are cleared.
    static std::unordered_map<std::string_view, int> profilerTargetIds;
    static std::vector<int> ownSectionStack;

    // Whether the profiler ran last frame: PostFxProfiler is a live setting, Ctrl+Shift+F10 turns it on
    // and off in game.
    static bool bProfilerRunning = false;

    // The game's target sections (see kProfilerTargets): the targets it has locked, innermost last; the
    // section open now, -1 for none; and how many of FusionFix's top level sections are open, which
    // pause the game's while they run.
    static std::vector<int> profilerTargetStack;
    static int nProfilerOpenTarget = -1;
    static int nProfilerOwnSections = 0;

    // Defined further down, in the order the frame uses them
    export void ResetProfilerSums();
    static void ProfilerStamp(IDirect3DDevice9* pDevice, int section, bool begin);
    static void SwitchProfilerTarget(IDirect3DDevice9* pDevice);
    static void InstallProfilerTargetHooks();

    static void ReleaseProfilerFrame(ProfilerFrame& f)
    {
        SAFE_RELEASE(f.disjoint);
        SAFE_RELEASE(f.freq);
        SAFE_RELEASE(f.start);
        SAFE_RELEASE(f.stop);
        for (auto& q : f.stamps)
            SAFE_RELEASE(q);
        f.count = 0;
        f.issued = false;
    }

    export void ReleaseProfiler()
    {
        for (auto& f : profilerFrames)
            ReleaseProfilerFrame(f);
        nProfilerFrame = -1;
        block = {};
        profilerTargetIds.clear();
        nProfilerTargets = 1;
        std::fill(profilerTargetStack.begin(),profilerTargetStack.end(),0);
        nProfilerOpenTarget = -1;
        nProfilerOwnSections = 0;
        ownSectionStack.clear();
    }

    static bool CreateProfilerFrame(IDirect3DDevice9* pDevice, ProfilerFrame& f)
    {
        if (f.disjoint)
            return true;
        bool ok = SUCCEEDED(pDevice->CreateQuery(D3DQUERYTYPE_TIMESTAMPDISJOINT, &f.disjoint)) &&
                  SUCCEEDED(pDevice->CreateQuery(D3DQUERYTYPE_TIMESTAMPFREQ, &f.freq)) &&
                  SUCCEEDED(pDevice->CreateQuery(D3DQUERYTYPE_TIMESTAMP, &f.start)) &&
                  SUCCEEDED(pDevice->CreateQuery(D3DQUERYTYPE_TIMESTAMP, &f.stop));
        if (!ok)
            ReleaseProfilerFrame(f);
        return ok;
    }

    // Every parent precedes its children. Fold the two counters together
    // once per report, including draws in sections shorter than one tick.
    static_assert([] {
        for (int i = 0; i < kProfSections; ++i)
            if (kProfilerSectionInfo[i].parent >= i) return false;
        return true;
    }());

    struct InclusiveCounts
    {
        double draws[kProfSections]{}, primitives[kProfSections]{};

        explicit InclusiveCounts(const RenderScene::GpuProfileBlock<kProfAll>& totals)
        {
            for (int i = kProfSections - 1; i >= 0; --i)
            {
                draws[i] += totals.draws[i];
                primitives[i] += totals.primitives[i];
                const int parent = kProfilerSectionInfo[i].parent;
                if (parent < 0) continue;
                draws[parent] += draws[i];
                primitives[parent] += primitives[i];
            }
        }
    };

    static void AddProfilerSection(std::vector<ProfilerRow>& rows, int section, int depth, double n, const InclusiveCounts& counts)
    {
        rows.push_back({ kProfilerSectionInfo[section].name, depth, block.ms[section] / n,
                         counts.draws[section] / n, counts.primitives[section] / n });
        double children = 0.0;
        bool any = false;
        for (int i = section + 1; i < kProfSections; ++i)
        {
            if (kProfilerSectionInfo[i].parent != section || (block.ms[i] <= 0.0 && !counts.draws[i]))
                continue;
            AddProfilerSection(rows, i, depth + 1, n, counts);
            children += block.ms[i];
            any = true;
        }
        if (any)
            rows.push_back({ "other", depth + 1, (std::max)(block.ms[section] - children, 0.0) / n,
                             block.draws[section] / n, block.primitives[section] / n });
    }

    static void WriteProfilerBlock()
    {
        {
            std::vector<ProfilerRow> rows;
            rows.reserve(kProfSections + nProfilerTargets);
            const InclusiveCounts counts(block);
            const double n = double(block.samples);
            double allDraws = 0.0, allPrimitives = 0.0, gameDraws = 0.0, gamePrimitives = 0.0;
            for (int i = 0; i < kProfAll; ++i)
            {
                allDraws += block.draws[i];
                allPrimitives += block.primitives[i];
                if (i >= kProfSections)
                {
                    gameDraws += block.draws[i];
                    gamePrimitives += block.primitives[i];
                }
            }
            rows.push_back({ "frame", -1, block.duration / n, allDraws / n, allPrimitives / n });
            double sections = 0.0;
            for (int i = 0; i < kProfSections; ++i)
            {
                if (kProfilerSectionInfo[i].parent >= 0 || (block.ms[i] <= 0.0 && !counts.draws[i]))
                    continue;
                AddProfilerSection(rows, i, 0, n, counts);
                sections += block.ms[i];
            }
            const double game = (std::max)(block.duration - sections, 0.0);
            rows.push_back({ "the game's other passes", 0, game / n, gameDraws / n, gamePrimitives / n });
            // By the target the game drew into, the most expensive first; what is left over is time no target
            // accounts for, such as the GPU waiting on the game.
            int order[kProfilerTargets];
            for (int i = 0; i < nProfilerTargets; ++i)
                order[i] = i;
            std::sort(order, order + nProfilerTargets,
                      [](int a, int b) { return block.ms[kProfSections + a] > block.ms[kProfSections + b]; });
            double targets = 0.0;
            for (int i = 0; i < nProfilerTargets; ++i)
            {
                const double t = block.ms[kProfSections + order[i]];
                if (t / n < 0.005)
                    continue;
                rows.push_back({ profilerTargetNames[order[i]], 1, t / n, block.draws[kProfSections + order[i]] / n,
                                 block.primitives[kProfSections + order[i]] / n });
                targets += t;
            }
            if (targets > 0.0)
                rows.push_back({ "other", 1, (std::max)(game - targets, 0.0) / n });

            FusionLog::Block log("PostFx", "Profiler");
            log.Printf("GPU milliseconds per frame, averaged over %d frames; device draws and primitives a frame\n", block.samples);
            for (const auto& row : rows)
                log.Printf("%*s%-*s %6.2f %7.0f %9.0f\n", 2 + row.depth * 2, "", 34 - row.depth * 2, row.name.c_str(), row.ms,
                           row.draws, row.primitives);
            std::lock_guard lock(lastBlockMutex);
            lastBlockRows = std::move(rows);
            nLastBlockFrames = block.samples;
            ++nBlocksWritten;
        }
        // A normal report boundary keeps the next block's pending frames.
        block = {};
    }

    static void ReadProfilerFrame(const ProfilerFrame& f)
    {
        if (f.counters.discard) return;
        BOOL disjoint = TRUE;
        UINT64 freq = 0, ticks[kProfilerStamps+2];
        if (f.disjoint->GetData(&disjoint, sizeof(disjoint), 0) != S_OK || disjoint ||
            f.freq->GetData(&freq, sizeof(freq), 0) != S_OK || !freq ||
            f.stop->GetData(&ticks[f.count+1], sizeof(UINT64), 0) != S_OK ||
            f.start->GetData(&ticks[0], sizeof(UINT64), 0) != S_OK)
            return;
        for (int i = 0; i < f.count; ++i)
            if (f.stamps[i]->GetData(&ticks[i+1], sizeof(UINT64), 0) != S_OK)
                return;
        if (block.Add(f.counters,freq,ticks,f.marks,f.count) && block.samples >= kProfilerAverage)
            WriteProfilerBlock();
    }

    // A settings reload or remote request starts at the next complete
    // frame. Still close the active disjoint query at the normal boundary.
    export void ResetProfilerSums()
    {
        block = {};
        for (auto& f : profilerFrames) f.counters.discard = true;
    }

    static void CountDraw(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT primitives)
    {
        if (!bProfilerRunning || nProfilerFrame < 0) return;
        auto& f = profilerFrames[nProfilerFrame];
        if (!f.issued || f.counters.discard) return;
        const int section = ownSectionStack.empty() ? nProfilerOpenTarget : ownSectionStack.back();
        if (section < 0 || section >= kProfAll) return;
        ++f.counters.draws[section];
        f.counters.primitives[section] += primitives;
    }

    // Once a frame, as post processing begins: closes this frame's queries and opens the next.
    export void ProfilerNextFrame(IDirect3DDevice9* pDevice)
    {
        if (!pDevice)
            return;
        // The debug server's requests: on while any waits, as before once none does
        static bool remote = false, enabledBefore = false;
        if (nRemoteRequests > 0)
        {
            if (!remote)
            {
                remote = true;
                enabledBefore = bEnabled;
                ResetProfilerSums();
            }
            bEnabled = true;
            if (bRemoteReset.exchange(false))
                ResetProfilerSums();
        }
        else if (remote)
        {
            remote = false;
            bEnabled = enabledBefore;
        }
        if (!bEnabled)
        {
            if (bProfilerRunning)
            {
                ReleaseProfiler();
                bProfilerRunning = false;
                FusionLog::Block log("PostFx", "Profiler");
                log.Printf("off\n");
            }
            return;
        }
        if (!bProfilerRunning)
        {
            ResetProfilerSums();
            bProfilerRunning = true;
            FusionLog::Block log("PostFx", "Profiler");
            log.Printf("on, a block every %d frames\n", kProfilerAverage);
        }
        InstallProfilerTargetHooks();
        static bool counting = false;
        if (!counting)
        {
            DrawCapture::AddObserver(&CountDraw);
            counting = true;
        }
        ownSectionStack.clear();
        // The target section open at the frame's end is closed in this frame and opened again in the next.
        const int target = nProfilerOpenTarget;
        if (target >= 0)
            ProfilerStamp(pDevice, target, false);
        nProfilerOpenTarget = -1;
        nProfilerOwnSections = 0;
        if (nProfilerFrame >= 0 && profilerFrames[nProfilerFrame].issued)
        {
            auto& cur = profilerFrames[nProfilerFrame];
            if (!cur.counters.discard && (FAILED(cur.stop->Issue(D3DISSUE_END)) ||
                FAILED(cur.freq->Issue(D3DISSUE_END)))) cur.counters.discard = true;
            if (FAILED(cur.disjoint->Issue(D3DISSUE_END))) cur.counters.discard = true;
        }
        nProfilerFrame = (nProfilerFrame + 1) % kProfilerFrames;
        auto& f = profilerFrames[nProfilerFrame];
        if (f.issued)
        {
            ReadProfilerFrame(f);
            f.issued = false;
        }
        if (!CreateProfilerFrame(pDevice, f))
        {
            bEnabled = false; // no timestamp queries on this device
            ReleaseProfiler();
            return;
        }
        f.count = 0;
        f.counters = {};
        f.issued = SUCCEEDED(f.disjoint->Issue(D3DISSUE_BEGIN));
        if (f.issued && FAILED(f.start->Issue(D3DISSUE_END))) f.counters.discard = true;
        SwitchProfilerTarget(pDevice);
    }

    static void ProfilerStamp(IDirect3DDevice9* pDevice, int section, bool begin)
    {
        if (!bEnabled || !pDevice || nProfilerFrame < 0 || section < 0)
            return;
        auto& f = profilerFrames[nProfilerFrame];
        if (!f.issued || f.counters.discard || f.count >= kProfilerStamps)
            return;
        auto& q = f.stamps[f.count];
        if ((!q && FAILED(pDevice->CreateQuery(D3DQUERYTYPE_TIMESTAMP, &q))) ||
            !q || FAILED(q->Issue(D3DISSUE_END)))
        {
            f.counters.discard = true;
            return;
        }
        f.marks[f.count++] = { section, begin };
    }

    static void SwitchProfilerTarget(IDirect3DDevice9* pDevice)
    {
        if (!bEnabled)
            return;
        const int want = nProfilerOwnSections > 0 ? -1
                       : kProfTargetScreen + (profilerTargetStack.empty() ? 0 : profilerTargetStack.back());
        if (want == nProfilerOpenTarget)
            return;
        if (nProfilerOpenTarget >= 0)
            ProfilerStamp(pDevice, nProfilerOpenTarget, false);
        if (want >= 0)
            ProfilerStamp(pDevice, want, true);
        nProfilerOpenTarget = want;
    }

    // The CPU time of FusionFix's own sections, as CPU scopes named "PostFx." and the section's path (render thread)
    static void CpuMark(int section, bool begin)
    {
        static int ids[kProfSections];
        static bool named = false;
        static LARGE_INTEGER started[kProfSections];
        if (!named)
        {
            for (int i = 0; i < kProfSections; ++i)
            {
                std::string path = kProfilerSectionInfo[i].name;
                for (int p = kProfilerSectionInfo[i].parent; p >= 0; p = kProfilerSectionInfo[p].parent)
                    path = std::string(kProfilerSectionInfo[p].name) + " / " + path;
                ids[i] = CpuScopes::Id(("PostFx." + path).c_str()).index;
            }
            named = true;
        }
        if (begin)
            QueryPerformanceCounter(&started[section]);
        else if (started[section].QuadPart && ids[section] >= 0)
        {
            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            CpuScopes::Add(ids[section], now.QuadPart - started[section].QuadPart);
            started[section].QuadPart = 0;
        }
    }

    export void ProfilerMark(IDirect3DDevice9* pDevice, int section, bool begin)
    {
        if (CpuScopes::bOn.load(std::memory_order_relaxed) && section >= 0 && section < kProfSections)
            CpuMark(section, begin);
        if (!bEnabled || !pDevice || nProfilerFrame < 0 || section < 0)
            return;
        const bool topLevel = section < kProfSections && kProfilerSectionInfo[section].parent < 0;
        if (topLevel && begin)
        {
            ++nProfilerOwnSections;
            SwitchProfilerTarget(pDevice);
        }
        ProfilerStamp(pDevice, section, begin);
        if (begin)
            ownSectionStack.push_back(section);
        else if (!ownSectionStack.empty() && ownSectionStack.back() == section)
            ownSectionStack.pop_back();
        if (topLevel && !begin && nProfilerOwnSections > 0)
        {
            --nProfilerOwnSections;
            SwitchProfilerTarget(pDevice);
        }
    }

    // The game's targets come and go through grcTextureFactoryPC's LockRenderTarget and
    // UnlockRenderTarget (vtable slots 15 and 16), which the game only calls through the vtable. The
    // two entries are replaced once the profiler runs, and only then.
    using LockRenderTargetFn = void(__thiscall*)(void*, uint32_t, rage::grcRenderTargetPC*, rage::grcRenderTargetPC*, uint32_t, bool, uint32_t);
    using UnlockRenderTargetFn = void(__thiscall*)(void*, uint32_t, void*, int32_t);
    static LockRenderTargetFn pfnLockRenderTarget = nullptr;
    static UnlockRenderTargetFn pfnUnlockRenderTarget = nullptr;

    static int ProfilerTargetId(rage::grcRenderTargetPC* rt)
    {
        if (!rt)
            return 0;
        const std::string_view name = rt->mName ? rt->mName : "unnamed target";
        if (auto it = profilerTargetIds.find(name); it != profilerTargetIds.end())
            return it->second;
        if (nProfilerTargets >= kProfilerTargets) return 0;
        const int id = nProfilerTargets++;
        profilerTargetNames[id] = name;
        profilerTargetIds.emplace(profilerTargetNames[id],id);
        return id;
    }

    static void __fastcall ProfilerLockRenderTarget(void* factory, void*, uint32_t index, rage::grcRenderTargetPC* color,
                                                    rage::grcRenderTargetPC* depth, uint32_t a5, bool a6, uint32_t mip)
    {
        pfnLockRenderTarget(factory, index, color, depth, a5, a6, mip);
        // Followed with the profiler off too, so the stack is right when it is turned on again in game.
        if (index != 0)
            return;
        // Shadow maps are drawn into a depth target alone. A lock the game never undid would grow the stack
        // for good; deeper than any nesting it uses, the stack starts over.
        if (profilerTargetStack.size() >= 16)
            profilerTargetStack.clear();
        profilerTargetStack.push_back(bEnabled ? ProfilerTargetId(color ? color : depth) : 0);
        if (bEnabled) SwitchProfilerTarget(rage::grcDevice::GetD3DDevice());
    }

    static void __fastcall ProfilerUnlockRenderTarget(void* factory, void*, uint32_t index, void* resolveFlags, int32_t unused)
    {
        pfnUnlockRenderTarget(factory, index, resolveFlags, unused);
        if (index != 0 || profilerTargetStack.empty())
            return;
        profilerTargetStack.pop_back();
        if (bEnabled) SwitchProfilerTarget(rage::grcDevice::GetD3DDevice());
    }

    static void InstallProfilerTargetHooks()
    {
        if (pfnLockRenderTarget || !rage::grcTextureFactory::g_pTextureFactory)
            return;
        auto* factory = rage::grcTextureFactoryPC::GetInstance();
        if (!factory)
            return;
        auto* vft = *reinterpret_cast<uintptr_t**>(factory);
        pfnLockRenderTarget = reinterpret_cast<LockRenderTargetFn>(vft[15]);
        pfnUnlockRenderTarget = reinterpret_cast<UnlockRenderTargetFn>(vft[16]);
        injector::WriteMemory(&vft[15], reinterpret_cast<uintptr_t>(&ProfilerLockRenderTarget), true);
        injector::WriteMemory(&vft[16], reinterpret_cast<uintptr_t>(&ProfilerUnlockRenderTarget), true);
    }

    // Times what runs from here to the end of the scope; a section below 0 times nothing.
    export struct ProfilerScope
    {
        IDirect3DDevice9* device;
        int section;
        ProfilerScope(IDirect3DDevice9* pDevice, int s) : device(pDevice), section(s) { ProfilerMark(device, section, true); }
        ~ProfilerScope() { ProfilerMark(device, section, false); }
        ProfilerScope(const ProfilerScope&) = delete;
        ProfilerScope& operator=(const ProfilerScope&) = delete;
    };
}
