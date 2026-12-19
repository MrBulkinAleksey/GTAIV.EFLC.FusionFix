#pragma once

#include <d3d12.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <vector>
#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>
#include <iterator>
#include "dxrscene.hpp"
#include "dxrhybrid.hpp"
#include "dxrsampling.hlsli"
#include "dxrpipelines.hpp"
#include "dxrlighthistory.hpp"
#include "dxrspritegroups.hpp"
#include "dxrneecache.hpp"
#include "dxrripples.hpp"

// Compiled from dxrreflections.hlsl (cs_6_5) by premake5 prebuildcommands into build/
#include "dxr_CameraNoise.h"
#include "dxr_ResetTiles.h"
#include "dxr_Classify.h"
#include "dxr_TileArgs.h"
#include "dxr_Trace.h"
#include "dxr_DirectTrace.h"
#include "dxr_TraceSorted.h"
#include "dxr_BuildLightGrid.h"
#include "dxr_CompactTrace.h"
#include <cstdio>
#include "dxr_FillReflection.h"
#include "dxr_Temporal.h"
#include "dxr_Filter.h"
#include "dxr_TraceGlass.h"
#include "dxr_UpdateProbes.h"
#include "dxr_IntegrateFog.h"
#include "dxr_ClassifyWater.h"
#include "dxr_TraceWater.h"
#include "dxr_TraceLighting.h"
#include "dxr_TraceDiffuseHits.h"
#include "dxr_ShadeLighting.h"
#include "dxr_ResolveLighting.h"
#include "dxr_TraceScene.h"
#include "dxr_CullScene.h"
#include "dxr_CullCasters.h"
#include "dxr_CasterVS.h"
#include "dxr_CasterPS.h"
#include "dxr_BuildRasterHiZ.h"
#include "dxr_RasterVS.h"
#include "dxr_RasterPS.h"
#include "dxr_FarHorizonVS.h"
#include "dxr_FarHorizonPS.h"
#include "dxr_ResolveVisibility.h"
#include "dxr_ShadeRaster.h"
#include "dxr_ShadeRasterWater.h"
#include "dxr_TraceRasterBounce.h"
#include "dxr_ClassifyRasterBounce.h"
#include "dxr_DiffuseRasterBounce.h"
#include "dxr_FastDiffuseRasterBounce.h"
#include "dxr_GlossyRasterBounce.h"
#include "dxr_WaveDiffuse.h"
#include "dxr_FastWaveDiffuse.h"
#include "dxr_WaveGlossy.h"
#include "dxr_ShadeQueuedSun.h"
#include "dxr_ShadePtSun.h"
#include "dxr_TraceSolarQueue.h"
#include "dxr_IntersectFirstDiffuse.h"
#include "dxr_ShadeFirstDiffuse.h"
#include "dxr_IntersectFirstGlossy.h"
#include "dxr_ShadeFirstGlossy.h"
#include "dxr_IntersectSecond.h"
#include "dxr_ShadeSecond.h"
#include "dxr_IntersectRasterFilm.h"
#include "dxr_ResolveRasterFilm.h"
#include "dxr_WaveSecond.h"
#include "dxr_WaveThird.h"
#include "dxr_BinBillboards.h"
#include "dxr_AccumulateRaster.h"
#include "dxr_ShadeRasterFilm.h"
#include "dxr_ResolveRasterOptics.h"
#include "dxr_CompositeRaster.h"
#include "dxr_FilterRaster.h"
#include "dxr_FilterRasterWide.h"
#include "dxr_FilterRasterFinal.h"
#include "dxr_PostFxExtract.h"
#include "dxr_PostFxCombine.h"
#include "dxr_CloudVolume.h"
#include "dxr_SkyCloudLut.h"
#include "dxr_RenderClouds.h"
#include "dxr_PrepareNrd.h"
#include "dxr_ResolveNrd.h"
#include "dxr_ResolveRawNrd.h"
#include "dxrnrd.hpp"

namespace DxrReflections
{
    namespace Protocol = RenderScene;
    using Microsoft::WRL::ComPtr;
    using LogFunction = void (*)(const char*, ...);

    struct alignas(16) Constants
    {
        float clipToRelativeWorld[4][4];
        float eyePosition[4];
        float worldToClip[4][4];
        float relativeWorldToPreviousClip[4][4];
        uint32_t renderSize[2];
        uint32_t frame;
        uint32_t parity;
        float jitter[2];
        float previousJitter[2];
        float sunDirection[3];
        float sunIntensity;
        float sunColor[3];
        float ambientScale;
        float skyZenithColor[3];
        float maxRayDistance;
        float skyHorizonColor[3];
        float fullRoughness;
        float ambientColor[3];
        float glossCutoff;
        float wetness;
        float nearClip;
        float farClip;
        uint32_t flags;
        uint32_t lightCount;
        float storefrontRange;
        float nightEmission;
        float glassRoughness;
        Protocol::Light lights[Protocol::MaxLights];
        float gridOrigin[4];
        uint32_t masks[256][8];
        float glassDepth[36][64];
        float budgetPressure;
        uint32_t cacheEpoch;
        float screenGIRange, screenGIRayLength;
        uint32_t cellKeys[256];
        uint32_t waterFlags, waterHistory;
        float waterIntensity;
        uint32_t emissionBandCount;
        uint32_t lampIndices[64];
        uint32_t lampMasks[256][2]; // two 32-bit masks per 24 m cell
        float waterTime;
        uint32_t flashWords, giMode, rippleCount;
        float signCenters[32][4], signExtents[32][4];
        uint32_t signMasks[256];
        Protocol::EmissiveDraw emission[Protocol::MaxEmissiveDraws];
        uint32_t flashMasks[8];
        Protocol::TickerData tickers;
        Protocol::WindowEmitter windows[Protocol::MaxWindows];
        static_assert(Protocol::MaxWindows <= 16 && Protocol::MaxLights <= 256);
        uint32_t windowMasks[256]; // 16 window bits, 8 emergency word bits, 8 fog height bits
        uint32_t previousToCurrent[Protocol::MaxLights / 2];
        float environment[8];
        float fogLightDensity, fogUniformTransmission;
        uint32_t probeHistory, qualityFlags;
    };
    static_assert(offsetof(Constants, lights) == 352);
    static_assert(sizeof(Constants) == 352 + Protocol::MaxLights * 64 + 16 + 8192 + 9216 + 16 + 1024 + 16 + 256 + 2048 + 16 + 2048 + 512 * 32 + 32 + sizeof(Protocol::TickerData) + sizeof(Constants::windows) + sizeof(Constants::windowMasks) + sizeof(Constants::previousToCurrent) + 32 + 16);
    static_assert(sizeof(Constants) <= 65536);

    struct alignas(16) SceneExtras
    {
        uint32_t billboardCount;
        float interiorFactor, dofFocus, dofStrength;
        float postFxGrade[4];
        float postFxScreen[4];
    };
    static_assert(sizeof(SceneExtras) == 48);

    // Balanced tree over at most 256 lights. Keep the original indices
    // intact for history and lens tags. Each leaf holds up to four indices.
    struct LightTree
    {
        struct Node { float lo[3], power, hi[3], inverseRadius; };
        Node nodes[128]{};
        uint32_t ids[256]{}, dense[8]{};

        void Build(const Constants& cb)
        {
            for (unsigned i = 0; i < cb.lightCount; ++i) ids[i] = i;
            for (unsigned i = 0; i < 256; ++i)
            {
                unsigned count = 0;
                for (auto mask : cb.masks[i]) count += std::popcount(mask);
                if (count > 48) dense[i / 32] |= 1u << (i % 32);
            }
            Split(cb, 1, 0, 64);
        }

        void Split(const Constants& cb, unsigned node, unsigned leaf, unsigned span)
        {
            // Derive boundaries from the same rational fractions as the GPU
            // even when the light count is not a power of two.
            const unsigned first = leaf * cb.lightCount / 64;
            const unsigned end = (leaf + span) * cb.lightCount / 64;
            auto& box = nodes[node];
            box.inverseRadius = 1e20f;
            for (unsigned j = first; j < end; ++j)
            {
                const auto& l = cb.lights[ids[j]];
                const float fogBound = 1.f + Protocol::LightFlags::VolumeGain(l.Flags);
                for (unsigned k = 0; k < 3; ++k)
                {
                    if (first == j) box.lo[k] = box.hi[k] = l.Position[k];
                    box.lo[k] = (std::min)(box.lo[k], l.Position[k]);
                    box.hi[k] = (std::max)(box.hi[k], l.Position[k]);
                    box.power = (std::max)(box.power, l.Color[k]*fogBound);
                }
                box.inverseRadius = (std::min)(box.inverseRadius, std::abs(l.InverseRadius));
            }
            if (node >= 64) return;
            unsigned axis = 0;
            for (unsigned k = 1; k < 3; ++k)
                if (box.hi[k]-box.lo[k] > box.hi[axis]-box.lo[axis]) axis = k;
            const unsigned mid = (leaf + span / 2) * cb.lightCount / 64;
            std::nth_element(ids + first, ids + mid, ids + end, [&](unsigned a, unsigned b) {
                const float x = cb.lights[a].Position[axis], y = cb.lights[b].Position[axis];
                return x < y || (x == y && a < b);
            });
            Split(cb, 2 * node, leaf, span / 2);
            Split(cb, 2 * node + 1, leaf + span / 2, span / 2);
        }
    };
    static_assert(sizeof(LightTree) == 5152 && Protocol::MaxLights == 256);

    // The direct frame fence covers both allocators. Submit only after the
    // SDK accepts the recording so discarded frames never publish fog work.
    template <UINT FrameSlots>
    struct AsyncFog
    {
        ComPtr<ID3D12CommandAllocator> computeAlloc[FrameSlots], tailAlloc[FrameSlots];
        ComPtr<ID3D12CommandAllocator> inputAlloc[FrameSlots], shadeAlloc[FrameSlots];
        ComPtr<ID3D12GraphicsCommandList> integrate, tail, lightingInputs, shade;
        ComPtr<ID3D12Fence> ready, done, lightingReady;
        uint64_t serial = 0;
        double ticksPerMs = 0;
        bool pending = false, failed = false, split = false;

        bool Prepare(ID3D12Device* dev, UINT slot, bool splitFog)
        {
            if (failed) return false;
            failed = true;
            auto open = [&](auto& allocator, auto& list, D3D12_COMMAND_LIST_TYPE type)
            {
                if (!allocator && FAILED(dev->CreateCommandAllocator(type, IID_PPV_ARGS(&allocator)))) return false;
                if (FAILED(allocator->Reset())) return false;
                if (list) return SUCCEEDED(list->Reset(allocator.Get(), nullptr));
                return SUCCEEDED(dev->CreateCommandList(0, type, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
            };
            if (!ready && FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&ready)))) return false;
            if (!done && FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&done)))) return false;
            if (!open(computeAlloc[slot], integrate, D3D12_COMMAND_LIST_TYPE_COMPUTE)) return false;
            if (!open(tailAlloc[slot], tail, D3D12_COMMAND_LIST_TYPE_DIRECT))
            {
                integrate->Close();
                return false;
            }
            split = splitFog;
            if (split)
            {
                const bool inputsOpen = (lightingReady || SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&lightingReady)))) &&
                    open(inputAlloc[slot], lightingInputs, D3D12_COMMAND_LIST_TYPE_COMPUTE);
                if (!inputsOpen || !open(shadeAlloc[slot], shade, D3D12_COMMAND_LIST_TYPE_DIRECT))
                {
                    if (inputsOpen) lightingInputs->Close();
                    integrate->Close();
                    tail->Close();
                    return false;
                }
            }
            failed = false;
            return true;
        }
    };

    // Completed direct queue intervals, available after the slot fence.
    struct RasterTimings
    {
        uint64_t sequence = 0;
        UINT frame = 0, mode = 0, options = 0, perf = 0, giMode = 0, sampling = 0;
        static constexpr const char* Names[] = {
            "shadow_maps","visibility","grid_material","clouds","bins","join","fog","probes","direct",
            "classify","diffuse_or_unified","glossy","second","third","water","accumulate","filter","film","final_post"};
        static constexpr size_t Count = sizeof(Names)/sizeof(Names[0]);
        std::array<double,Count> ms{};
        // The first four counters are collected on all independent frames.
        static constexpr const char* EventNames[] = {
            "world_hits","rays","screen_hits","endpoints",
            "vehicle","skin","foliage","moving","metal_coat","broad","plain","other",
            "reject_key","reject_bounds","reject_face","reject_depth","reject_angle","reject_material","reject_emitter","reject_continuation",
            "deny_material","deny_footprint","eligible","terminated","cold","interpolated","refresh","reuse",
            "cache_miss","emitter_fallback","matte","full",
            "primary_candidates","primary_nonfill","primary_fill","primary_reservoir","sun_map","sun_fallback","zero_fill","fill_map",
            "fill_fallback","lamp_map","lamp_fallback","blocker","secondary_candidates","matte_candidates","probes4","probes8",
            "weighted_fill","selected_fill","glossy_rays","diffuse_rays","water","miss","moving_hit","static_hit",
            "film_reuse","occupied","nrd_missing","nrd_spec_fill","invalid_diffuse","invalid_spec","grid_blocker","secondary_queries",
            "contact_sun","contact_blocked","sun_sigma","emergency","fixed","spot","window","vehicle_light",
            "shadowed_fill","wrapped_fill","outdoor_fill","rank1","rank2","rank3","rank4","pane_tests",
            "lookup","key_mismatch","tag_mismatch","expired","nonfinite","refresh_due","refresh_age","written",
            "cutout_input","cutout_visible","decal_input","decal_applied","native_color","effects","nrd_diff_repaired","nrd_spec_repaired",
            "sun_queries","primary_queries","diffuse_queries","glossy_queries","fill_queries","window_range","window_lit",
            "emitter_height_reject","diffuse_thinned","film_skipped","far_guides","guides","windows","receiver_empty","geometry_changes","motion_changes"};
        static constexpr size_t EventCount = sizeof(EventNames)/sizeof(EventNames[0]);
        bool independent = false, census = false;
        Protocol::CameraPathPolicy pathPolicy{};
        UINT cameraBudgetMs = 0, cameraLevel = 0, worldCacheBytes = 0, domains = DefaultDomains;
        std::array<UINT,EventCount> events{};
        static constexpr const char* SamplingNames[]={"ris_primary","ris_secondary","tree_receivers",
            "tree_draws","shadow_moving","shadow_refresh","film_guides","film_reused",
            "pt_diffuse_eligible","pt_diffuse_skipped",
            "sun_c0_lookups","sun_c1_lookups","sun_c2_lookups","sun_c3_lookups","sun_c4_lookups",
            "sun_edge_sigma","sun_pcss","lamp_pcss","probe_visibility","probe_blocked","sun_deferred",
            "sun_queue","second_surface","second_miss","second_matte","film_surface",
            "film_water","film_sky","film_rejected","film_material",
            "film_bad_key","film_offscreen","film_face_miss","film_depth_miss","film_angle_miss",
            "film_unsafe","film_view_miss","film_invalid","film_world_candidates","film_world_hits",
            "first_diffuse_hit","first_diffuse_miss","first_diffuse_skip",
            "first_glossy_hit","first_glossy_miss","first_glossy_skip",
            "film_collisions","rain_queries","hiz_candidates","hiz_oversize",
#define DXR_EVENT_NAME(symbol,index,column) #column,
            DXR_PT_EVENTS(DXR_EVENT_NAME)
#undef DXR_EVENT_NAME
        };
        static constexpr size_t SamplingCount = sizeof(SamplingNames)/sizeof(SamplingNames[0]);
        std::array<UINT,SamplingCount> samplingEvents{};
        ShadowWork shadows{};
        static constexpr const char* DetailNames[]={
            "sun_c0_static_ms","sun_c1_static_ms","sun_c2_static_ms","sun_c3_static_ms","sun_c4_static_ms",
            "sun_c0_moving_ms","sun_c1_moving_ms","sun_c2_moving_ms","sun_c3_moving_ms","sun_c4_moving_ms",
            "probe_1m_ms","probe_4m_ms","probe_16m_ms","probe_50cm_ms",
            "optics_setup_ms","composite_raster_ms",
            "sun_queue_ms","second_intersect_ms","film_intersect_ms",
            "first_diffuse_intersect_ms","first_glossy_intersect_ms"};
        static constexpr size_t DetailCount = sizeof(DetailNames)/sizeof(DetailNames[0]);
        std::array<double,DetailCount> detailMs{};
        static constexpr const char* InvocationNames[]={"sun_threads","second_threads","film_threads",
            "first_diffuse_threads","first_glossy_threads"};
        static constexpr size_t InvocationCount=sizeof(InvocationNames)/sizeof(InvocationNames[0]);
        std::array<uint64_t,InvocationCount> invocations{};
        UINT batches=1, filmQueue=0, capacityWidth=0, capacityHeight=0;
        UINT splitMask=0, measuredMask=0, dormant=0, changedKeys=0, rebuilt=0, deferred=0;
        UINT lateSun=0, rotatedSun=0, filmSlots=0;
    };

    template <UINT FrameSlots>
    class Pass
    {
    public:
        void SetAdapter(UINT vendor, UINT id, bool radv, const wchar_t* cacheFolder)
        {
            compiler.SetCacheFolder(cacheFolder);
            adapterKey = (uint64_t(vendor) << 32) | id;
            directTrace = radv;
        }

        static void TransitionLighting(ID3D12GraphicsCommandList* cmd, ID3D12Resource* resource, bool read)
        {
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition.pResource = resource;
            barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            if (!read) std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
            cmd->ResourceBarrier(1, &barrier);
        }

        void InvalidateHistory()
        {
            raster.lastMode = 0;
            hasHistory = false;
            gridReady = false;
            lastLightGridHash = 0;
            previousGlass = false;
        }

        bool ReflectionWritten() const { return wroteMotion || clearedReflection; }
        bool MotionReady() const { return wroteMotion; }
        uint32_t ActiveSceneView() const { return drawnView; }
        ID3D12Resource* MotionTexture() const { return reflectionMotion.Get(); }
        const RasterTimings& LastRasterTimings() const { return lastTimings; }
        bool CanReduceRaster() const { return raster.canReduce; }
        ID3D12Resource* RasterDepth() const { return raster.deviceDepth.Get(); }
        ID3D12Resource* RasterMotion() const { return raster.motion.Get(); }
        ID3D12Resource* hudOverlay = nullptr;
        void SetHudOverlay(ID3D12Resource* overlay) { hudOverlay = overlay; }
        void SetExportGuides(bool enable) { raster.exportGuides = enable; }
        void SetPathPolicy(Protocol::CameraPathPolicy policy) { pathPolicy = policy; }
        void SetSamplingDomains(UINT domains) { samplingDomains = domains & AllowedDomains; }
        void SetCameraDiagnostic(UINT channel) { cameraDiagnostic = channel; }
        ID3D12Resource* CameraDiagnostic() const { return raster.diagnostic.Get(); }
        ID3D12Resource* RasterDiffuseAlbedo() const { return raster.diffuseAlbedo.Get(); }
        ID3D12Resource* RasterSpecularAlbedo() const { return raster.specularAlbedo.Get(); }
        ID3D12Resource* RasterNormalRoughness() const { return raster.normalRoughness.Get(); }
        // The offline reader runs after submission and restores each tracked state.
        template<class Visit>
        bool VisitReconstruction(Visit visit) const
        {
            constexpr UINT required = RasterNrd | RasterExportGuides;
            if ((raster.lastGiMode & required)!=required || raster.nrdPipeFailed) return false;
            auto texture = [&](const char* name, const DxrNrd::TrackedTexture& t) {
                visit(name,t.resource.Get(),t.state,raster.lastGiMode);
            };
            texture("motion",nrd.inMv);
            texture("normal_roughness",nrd.inNormalRoughness);
            texture("view_z",nrd.inViewZ);
            texture("diffuse_hit",nrd.inDiffRadHit);
            texture("specular_hit",nrd.inSpecRadHit);
            texture("penumbra",nrd.inPenumbra);
            visit("diffuse_albedo",RasterDiffuseAlbedo(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,raster.lastGiMode);
            visit("specular_albedo",RasterSpecularAlbedo(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,raster.lastGiMode);
            visit("surface_motion",RasterMotion(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,raster.lastGiMode);
            visit("device_depth",RasterDepth(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,raster.lastGiMode);
            texture("relax_diffuse",nrd.outDiffRadHit);
            texture("relax_specular",nrd.outSpecRadHit);
            texture("sigma_shadow",nrd.outShadow);
            return true;
        }
        bool Failed() const { return failed; }
        bool PipelinesPending() const { return pipelinesPending && !failed; }

        void Release()
        {
            previousLenses = {};
            previousLampCount = 0;
            previousSigns = {};
            previousNight = 0.f;
            compiler.Cancel();
            nrd.Shutdown();
            pipelineFlags = D3D12_PIPELINE_STATE_FLAG_NONE;
            compactTrace = coreReady = clearedReflection = wroteMotion = false;
            resetTiles.Reset();
            classify.Reset();
            tileArgs.Reset();
            indirect.Reset();
            counters.Reset();
            std::fill_n(counterReady, FrameSlots, false);
            std::fill_n(lensReady, FrameSlots, false);
            std::fill_n(timingSumsMs, TimestampsPerFrame - 1, 0.0);
            std::fill_n(events, EventCount, 0ull);
            timingSamples = profiles = budgetSamples = 0;
            budgetSum = pressure = target = 0;
            activeWidth = activeHeight = 0;
            previousGlass = lastPressure = false;
            psoTrace.Reset();
            psoSorted.Reset();
            sortedFailed = gridFailed = false;
            lastPaths = ~0u;
            psoFill.Reset();
            psoTemporal.Reset();
            psoFilter.Reset();
            psoGlass.Reset();
            psoLighting.Reset();
            psoDiffuseHits.Reset();
            psoShadeLighting.Reset();
            deferredFailed = false;
            psoProbes.Reset();
            psoFog.Reset();
            psoBuildGrid.Reset();
            lightGrid.Reset();
            gridReady = false;
            lastLightGridHash = 0;
            psoWater.Reset();
            classifyWater.Reset();
            waterTilesFailed = waterDetected = false;
            std::fill_n(waterProbeReady, FrameSlots, false);
            psoResolve.Reset();
            psoScene.Reset();
            sceneViewFailed = false;
            drawnView = 0;
            lightingFailed = false;
            rootSig.Reset();
            srvUavHeap.Reset();
            clearCpuHeap.Reset();
            lastTimings = {};
            queryHeap.Reset();
            invocationHeap.Reset();
            queryReadback.Reset();
            constantBuffer.Reset();
            mappedConstants = nullptr;
            neeTriangleBuffer.Reset();
            mappedNeeTriangles = nullptr;
            ReleaseSizeDependent();
            radianceCache.Reset();
            device = nullptr;
            initialized = false;
            failed = false;
            hasHistory = false;
            cacheCleared = false;
            glassFailed = false;
            sceneEpoch = 0;
            std::fill_n(timingWritten, FrameSlots, false);
        }

        bool CameraFailed() const { return sceneViewFailed || raster.failed; }

        // True when this list wrote the optional storefront texture.
        bool Execute(ID3D12GraphicsCommandList*& cmd, AsyncFog<FrameSlots>* asyncFog, ID3D12CommandQueue* queue, UINT frameSlot, const DxrScene::Scene& scene,
            ID3D12Resource* color, ID3D12Resource* depth, ID3D12Resource* normal,
            ID3D12Resource* specular, ID3D12Resource* ssr, ID3D12Resource* output,
            ID3D12Resource* glass, ID3D12Resource* glassColor, ID3D12Resource* diffuse, ID3D12Resource* material, ID3D12Resource* water,
            ID3D12Resource* environment, const float* environmentView, ID3D12Resource* motion, ID3D12Resource* reactive,
            uint32_t width, uint32_t height, ID3D12Resource* nativeOutput, ID3D12Resource*& litColor, LogFunction log, bool independent = false)
        {
            pipelinesPending = false;
            wroteMotion = clearedReflection = false;
            drawnView = 0;
            if (failed || !scene.HasTop() || (!independent && (!color || !depth || !normal || !specular)) || !output || !width || !height)
                return false;
            const auto* frame = scene.Frame();
            if (!frame || (frame->Flags & Protocol::ReflectionFlags::Enabled) == 0)
                return false;

            try
            {
                slot = frameSlot;
                retiredLayers[slot].Reset();
                const uint32_t disabled = frame->Fx.DisabledOptimizations;
                if (disabled != lastDisabled)
                {
                    log("DXR performance comparison: disabled mask %u", disabled);
                    lastDisabled = disabled;
                    timingSamples = profiles = 0;
                    std::fill_n(timingSumsMs, TimestampsPerFrame-1, 0.0);
                    std::fill_n(events, EventCount, 0ull);
                    std::fill_n(timingWritten, FrameSlots, false);
                    std::fill_n(counterReady, FrameSlots, false);
                }
                if (!initialized)
                    Init(scene.Device5(), queue, log);
                if (!independent && !coreReady && !PrepareCore(log))
                {
                    // A zero alpha tells the game to use its original reflection.
                    // Never export stale UAV contents or motion while compiling.
                    InvalidateHistory();
                    if (frame->Flags & Protocol::ReflectionFlags::Reflections)
                    {
                        ClearOutput(cmd, output, 0);
                        clearedReflection = true;
                    }
                    if (glass) ClearOutput(cmd, glass, 7);
                    return glass != nullptr;
                }
                const auto capacity = output->GetDesc();
                if (width != activeWidth || height != activeHeight)
                {
                    hasHistory = false;
                    budgetSum = 0;
                    budgetSamples = 0;
                }
                activeWidth = width;
                activeHeight = height;
                if (capacity.Width != texWidth || capacity.Height != texHeight)
                {
                    ReleaseSizeDependent();
                    texWidth = UINT(capacity.Width);
                    texHeight = capacity.Height;
                    CreateTileBuffers(texWidth, texHeight);
                }
                // Keep the normal path alive until the optional primary-ray PSO is ready.
                bool sceneView = false;
                const bool rasterView = frame->Fx.Debug >= Protocol::RasterView;
                const bool cameraRays = independent && (frame->Fx.Debug == 21u || frame->Fx.Debug == 22u);
                const UINT cameraSampling = cameraRays ?
                    frame->Sampling & (Protocol::CameraSampling::Allowed | Protocol::CameraSampling::Reference) : 0u;
                const bool rasterPrimary = cameraRays && (frame->Fx.Debug == 21u || frame->Fx.Debug == 22u) &&
                    (scene.RasterDisabled() & Protocol::RasterExperiment::RasterPrimary) &&
                    (frame->SceneEpoch & Protocol::RasterEpoch);
                if (frame->Fx.Debug >= Protocol::SceneView && !sceneViewFailed)
                {
                    try
                    {
                        if (rasterView ? frame->NearClip > 0 && frame->FarClip > frame->NearClip &&
                            PrepareRaster(scene,frame->Fx.Debug,cameraRays,rasterPrimary,frame->Water && (water || cameraRays),log) :
                            Pipeline(psoScene, log, "TraceScene", DxrTraceSceneShader))
                        {
                            if (!nativeOutput && !litComposite)
                                litComposite = CreateUavTexture(texWidth, texHeight, DXGI_FORMAT_R16G16B16A16_FLOAT);
                            sceneView = true;
                        }
                    }
                    catch (const std::exception& ex)
                    {
                        sceneViewFailed = true;
                        log("DXR scene view unavailable: %s", ex.what());
                    }
                }
                if (independent && (!rasterView || !sceneView))
                {
                    // Show the original frame during camera pipeline compilation.
                    // Live integrations must still retire last frame's side outputs.
                    InvalidateHistory();
                    if (output != nativeOutput && (frame->Flags & Protocol::ReflectionFlags::Reflections))
                    {
                        ClearOutput(cmd,output,0);
                        clearedReflection = true;
                    }
                    if (glass) ClearOutput(cmd,glass,7);
                    return glass != nullptr;
                }
                // Lighting-only sessions need none of the six full-size reflection UAVs.
                // Keep allocated targets alive across toggles for in-flight descriptor slices.
                const bool reflections = !sceneView && (frame->Flags & Protocol::ReflectionFlags::Reflections) != 0;
                if (reflections && !reflectionGuide)
                {
                    const auto start = GetTickCount64();
                    CreateReflectionTargets(texWidth, texHeight);
                    try { mirrorLayer = CreateUavTexture(texWidth, texHeight, DXGI_FORMAT_R32_UINT); }
                    catch (const std::exception& ex) { log("DXR sharp layer unavailable: %s", ex.what()); }
                    log("DXR reflection buffers MiB (estimated): guide/motion/history %.1f, radiance cache %.1f",
                        double(texWidth) * texHeight * (mirrorLayer ? 52 : 48) / 1048576.0, double(RadianceWidth) * RadianceHeight * 4 / 1048576.0);
                    log("DXR reflection targets %ux%u allocated in %llu ms", texWidth, texHeight, GetTickCount64() - start);
                }

                const float requested = (frame->Flags & Protocol::ReflectionFlags::Budget) ? frame->TargetMs : 0.f;
                if ((requested > 0) != (target > 0) || frame->SceneEpoch != sceneEpoch || !hasHistory)
                {
                    if (requested != target || frame->SceneEpoch != sceneEpoch) pressure = 0;
                    budgetSum = 0;
                    budgetSamples = 0;
                }
                target = requested;
                ReadCounters(log);
                ReadTimings(log);

                if (!sceneView && glass && !psoGlass && !glassFailed)
                {
                    try
                    {
                        Pipeline(psoGlass, log, "TraceGlass", DxrTraceGlassShader);
                    }
                    catch (const std::exception& ex)
                    {
                        glassFailed = true;
                        log("DXR storefront reflections disabled: %s", ex.what());
                    }
                }
                if (!sceneView && glass && psoGlass && !glassHitDistance && !glassFailed)
                {
                    try
                    {
                        glassHitDistance=CreateUavTexture((texWidth+1)/2,(texHeight+1)/2,DXGI_FORMAT_R32_FLOAT);
                    }
                    catch (const std::exception& e)
                    {
                        glassFailed=true;
                        log("DXR glass history allocation failed: %s",e.what());
                    }
                }
                const bool traceGlass = !sceneView && glass && psoGlass && glassHitDistance;
                namespace F = Protocol::ReflectionFlags;
                bool traceWater = !sceneView && water && frame->Water && frame->Water != Protocol::WaterFlags::GuideOnly &&
                    !waterFailed && !lightingFailed;
                bool waterTiles = traceWater && workList && !waterTilesFailed;
                if (waterTiles)
                {
                    try
                    {
                        if (!Pipeline(classifyWater, log, "ClassifyWater", DxrClassifyWaterShader))
                            waterTiles = traceWater = false;
                    }
                    catch (const std::exception& ex)
                    {
                        waterTilesFailed = true;
                        waterTiles = false;
                        log("DXR water using direct dispatch: %s", ex.what());
                    }
                }
                // During discovery the classifier only reads the guide. Never
                // wait for its result or allocate history for an empty mask.
                const bool detectWater = waterTiles && counters && !waterDetected && !psoWater;
                ReflectorTiles mirrorTiles{};
                if (!sceneView || (rasterView && frame->Fx.Debug >= 21u))
                    ProjectReflectors(scene,*frame,mirrorTiles);
                // A reflection-only session still needs colour resolve when
                // a front-facing inset projects into the current viewport.
                const bool hasMedia = scene.HasMedia();
                const bool hasMirrors = std::any_of(mirrorTiles.begin(),mirrorTiles.end(),[](uint32_t bits) { return bits != 0; });
                const bool resolveColour = hasMedia || hasMirrors || (frame->Flags & F::Lighting);
                bool lighting = !sceneView && !lightingFailed && ((traceWater && !detectWater) || resolveColour);
                const bool wantsSurface = (frame->Flags & (F::Lighting & ~F::Fog)) != 0;
                if (lighting)
                {
                    try
                    {
                        const bool resolveReady = Pipeline(psoResolve, log, "ResolveLighting", DxrResolveLightingShader);
                        const bool surfaceReady = !wantsSurface || Pipeline(psoLighting, log, "TraceLighting", DxrTraceLightingShader);
                        lighting = resolveReady && surfaceReady;
                    }
                    catch (const std::exception& ex)
                    {
                        lighting = false;
                        lightingFailed = true;
                        log("DXR lighting disabled: %s", ex.what());
                    }
                }
                if (detectWater) traceWater = false;
                if (traceWater)
                {
                    try { traceWater = Pipeline(psoWater, log, "TraceWater", DxrTraceWaterShader); }
                    catch (const std::exception& ex)
                    {
                        traceWater = false;
                        waterFailed = true;
                        log("DXR water disabled: %s", ex.what());
                    }
                }
                lighting = lighting && (traceWater || resolveColour);
                const bool surfaceLighting = lighting && wantsSurface;
                if (surfaceLighting && (frame->Flags & (F::LocalShadows | F::SunShadows)) && !blockers && !blockersFailed)
                {
                    try { blockers = CreateUavTexture(((texWidth+1)/2)*2, (texHeight+1)/2, DXGI_FORMAT_R32_UINT); }
                    catch (const std::exception& ex)
                    {
                        blockersFailed = true;
                        log("DXR opaque blocker cache unavailable: %s", ex.what());
                    }
                }
                if (lighting && ((!nativeOutput && !litComposite) || (surfaceLighting && !lightingDelta)))
                {
                    try
                    {
                        if (!nativeOutput && !litComposite) litComposite = CreateUavTexture(texWidth, texHeight, DXGI_FORMAT_R16G16B16A16_FLOAT);
                        if (surfaceLighting && !lightingDelta)
                        {
                            lightingDelta = CreateUavTexture((texWidth + 1) / 2, (texHeight + 1) / 2, DXGI_FORMAT_R16G16B16A16_FLOAT);
                            // History is optional on devices close to their memory budget.
                            try
                            {
                                auto halfTarget = [&] { return CreateUavTexture((texWidth + 1) / 2, (texHeight + 1) / 2, DXGI_FORMAT_R16G16B16A16_FLOAT); };
                                previousLighting = halfTarget();
                                lightingSurface = halfTarget();
                                previousSurface = halfTarget();
                                try
                                {
                                    auto first = halfTarget();
                                    fastLighting = halfTarget();
                                    oldFastLighting.Swap(first);
                                }
                                catch (const std::exception& ex)
                                {
                                    log("DXR short lighting history unavailable: %s", ex.what());
                                }
                            }
                            catch (const std::exception& ex)
                            {
                                previousLighting.Reset();
                                lightingSurface.Reset();
                                previousSurface.Reset();
                                log("DXR lighting using spatial filtering only: %s", ex.what());
                            }
                        }
                        log("DXR lighting buffers allocated, %.1f MiB", double(texWidth) * texHeight * ((litComposite ? 8 : 0) + (fastLighting ? 12 : previousLighting ? 8 : (lightingDelta ? 2 : 0))) / 1048576.0);
                    }
                    catch (const std::exception& ex)
                    {
                        lighting = false;
                        lightingFailed = true;
                        log("DXR lighting disabled: %s", ex.what());
                    }
                }

                if (lighting && traceWater && !waterDelta)
                {
                    try
                    {
                        auto half = [&](DXGI_FORMAT format) {
                            return CreateUavTexture((texWidth + 1) / 2, (texHeight + 1) / 2, format);
                        };
                        auto delta = half(DXGI_FORMAT_R16G16B16A16_FLOAT);
                        auto history = half(DXGI_FORMAT_R16G16B16A16_FLOAT);
                        auto normals = half(DXGI_FORMAT_R32_UINT);
                        auto previous = half(DXGI_FORMAT_R32_UINT);
                        waterDelta.Swap(delta);
                        previousWater.Swap(history);
                        waterNormals.Swap(normals);
                        previousWaterNormals.Swap(previous);
                    }
                    catch (const std::exception& ex)
                    {
                        traceWater = false;
                        waterFailed = true;
                        lighting = resolveColour;
                        log("DXR water disabled: %s", ex.what());
                    }
                }

                ID3D12DescriptorHeap* heaps[] = { srvUavHeap.Get() };
                cmd->SetDescriptorHeaps(1, heaps);
                const bool sceneChanged = sceneEpoch != frame->SceneEpoch;
                if (sceneChanged)
                    hasHistory = false;
                const bool resetCache = sceneChanged || !cacheCleared || (frame->Flags & Protocol::ReflectionFlags::ResetCache) != 0;
                if (resetCache)
                {
                    const UINT zeros[4] = { 0, 0, 0, 0 };
                    const auto gpuHandle = GpuHandle(RadianceCacheSlot); // u6 = radianceCache
                    const auto cpuHandle = clearCpuHeap->GetCPUDescriptorHandleForHeapStart();
                    cmd->ClearUnorderedAccessViewUint(gpuHandle, cpuHandle, radianceCache.Get(), zeros, 0, nullptr);
                    UavBarrier(cmd, radianceCache.Get());
                    cacheCleared = true;
                }

                // Update constants
                Constants cb{};
                std::memcpy(cb.clipToRelativeWorld, frame->ClipToRelativeWorld, sizeof(cb.clipToRelativeWorld));
                std::memcpy(cb.eyePosition, frame->EyePosition, sizeof(frame->EyePosition));
                std::memcpy(cb.worldToClip, frame->WorldToClip, sizeof(cb.worldToClip));
                std::memcpy(cb.relativeWorldToPreviousClip, frame->RelativeWorldToPreviousClip, sizeof(cb.relativeWorldToPreviousClip));
                cb.renderSize[0] = width;
                cb.renderSize[1] = height;
                cb.frame = frame->FrameIndex;
                const bool cameraEnvironment = cameraRays && !(scene.RasterDisabled() & Protocol::RasterExperiment::NoClouds);
                if ((cameraEnvironment || (reflections && material)) && environment && environmentView &&
                    environmentView[3] > 0.f && environmentView[3] <= 3.f)
                    std::memcpy(cb.environment, environmentView, sizeof(cb.environment));
                if (frame->Tickers.Count) cb.tickers = frame->Tickers;
                else cb.tickers.LensReplayMask = frame->Tickers.LensReplayMask;
                cb.waterFlags = ((lighting && traceWater) || (sceneView && (water || cameraRays))) ? frame->Water : 0u;
                float travel = 0, alignment = 0;
                for (int k = 0; k < 3; ++k)
                {
                    const float d = cb.eyePosition[k] - waterEye[k];
                    travel += d*d;
                    alignment += cb.worldToClip[3][k] * waterForward[k];
                }
                cb.waterHistory = cb.waterFlags && lastWater == cb.waterFlags && travel < 64.f && alignment > 0.8f;
                const bool tiledWater = cb.waterFlags && waterTiles;
                if (tiledWater) cb.waterHistory |= 2u;
                cb.waterIntensity = frame->WaterIntensity;
                cb.waterTime = float(frame->WaterTimeMs % 1000000u) * 0.001f;
                // Primary raster views do not use the reflection ping-pong buffers.
                cb.parity = sceneView && rasterView ? frame->Fx.Debug : parity;
                cb.jitter[0] = frame->Jitter[0];
                cb.jitter[1] = frame->Jitter[1];
                cb.previousJitter[0] = frame->PreviousJitter[0];
                cb.previousJitter[1] = frame->PreviousJitter[1];
                for (int i = 0; i < 3; ++i)
                {
                    cb.sunDirection[i] = frame->SunDirection[i];
                    cb.sunColor[i] = frame->SunColor[i];
                    cb.skyZenithColor[i] = frame->SkyZenithColor[i];
                    cb.skyHorizonColor[i] = frame->SkyHorizonColor[i];
                    cb.ambientColor[i] = frame->AmbientColor[i];
                }
                cb.sunIntensity = frame->SunIntensity;
                cb.ambientScale = frame->AmbientScale;
                if (sceneView)
                {
                    // The game's sky shader can supply normalized tint or no
                    // colour at all. Bound daylight from below using the same
                    // hemisphere and directional irradiance as opaque shading.
                    const float daylight = 1.f-std::clamp(frame->NightEmission,0.f,1.f);
                    const float elevation = std::clamp(cb.sunDirection[2],0.f,1.f);
                    const float clear = 1.f-std::clamp(frame->CloudCover,0.f,1.f);
                    constexpr float blueSky[] = {0.32f,0.62f,1.f};
                    for (int i=0; i<3; ++i)
                    {
                        const float ambient = (std::max)(0.f,cb.ambientColor[i]*cb.ambientScale);
                        const float sun = (std::max)(0.f,cb.sunColor[i]*cb.sunIntensity)*elevation;
                        const float sky = daylight*(1.75f*ambient+0.85f*sun+0.35f);
                        const float tint = 1.f-clear*(1.f-blueSky[i]);
                        cb.skyZenithColor[i] = (std::max)(sky*tint,cb.skyZenithColor[i]);
                        cb.skyHorizonColor[i] = (std::max)(sky*(0.85f+0.45f*tint),cb.skyHorizonColor[i]);
                    }
                }
                cb.maxRayDistance = frame->MaxRayDistance;
                cb.fullRoughness = frame->FullRoughness;
                cb.screenGIRange = frame->ScreenGIRange;
                cb.screenGIRayLength = frame->ScreenGIRayLength;
                cb.glossCutoff = frame->GlossCutoff;
                cb.wetness = frame->Wetness;
                cb.nearClip = frame->NearClip;
                cb.farClip = frame->FarClip;
                cb.flags = frame->Flags;
                if (independent) cb.flags &= F::Enabled | F::Emissive | F::Fog | F::ResetCache;
                if (!lighting) cb.flags &= ~(F::Lighting | F::Reservoirs);
                if (sceneView)
                {
                    cb.flags &= ~(F::Profile | F::HistoryValid);
                    if (frame->Fx.Debug == Protocol::SceneView || rasterView) cb.flags |= frame->Flags & F::Emissive;
                    if (rasterView && frame->Fx.Debug >= 21u)
                    {
                        cb.flags |= frame->Flags & F::Fog;
                        if (cameraRays && !(frame->Fx.Paint.DisabledQuality & 1u) &&
                            (scene.RasterDisabled() & Protocol::RasterExperiment::WorldCache))
                            cb.flags |= F::Probes;
                        // Independent DX12 camera always renders volumetric fog whenever
                        // the scene supplies non-zero fog density (no host fog fallback).
                        if (rasterView && (frame->FogDensity > 0.f || frame->FogLightDensity > 0.f))
                            cb.flags |= F::Fog;
                    }
                }
                // Keep individual optional passes independent on low-memory devices.
                auto prepare = [&](uint32_t flag, auto create)
                {
                    if ((!lighting && !(sceneView && rasterView && (flag == F::Fog || flag == F::Probes))) || !(cb.flags & flag)) return;
                    if (!(unavailable & flag))
                    {
                        try { create(); }
                        catch (const std::exception& ex)
                        {
                            unavailable |= flag;
                            log("DXR optional pass %08x unavailable: %s", flag, ex.what());
                        }
                    }
                    cb.flags &= ~unavailable;
                };
                prepare(F::Probes, [&]
                {
                    if (!Pipeline(psoProbes, log, "UpdateProbes", DxrUpdateProbesShader))
                    {
                        cb.flags &= ~F::Probes;
                        return;
                    }
                    if (!probes) probes = CreateUavTexture(16 * 9, 16 * 8 * 4, DXGI_FORMAT_R16G16B16A16_FLOAT);
                    if (!nextProbes) nextProbes = CreateUavTexture(16 * 9, 16 * 8 * 4, DXGI_FORMAT_R16G16B16A16_FLOAT);
                });
                prepare(F::Fog, [&]
                {
                    if (!Pipeline(psoFog, log, "IntegrateFog", DxrIntegrateFogShader))
                    {
                        cb.flags &= ~F::Fog;
                        return;
                    }
                    if (!froxels) froxels = CreateUavTexture(160, 90, DXGI_FORMAT_R16G16B16A16_FLOAT, 33);
                    if (!fogCells && !fogCacheFailed && !frame->LegacyFog)
                    {
                        try
                        {
                            constexpr UINT bytes = 160 * 90 * 32 * 16;
                            auto first = MakeBuffer(bytes);
                            oldFogCells = MakeBuffer(bytes);
                            fogCells = std::move(first);
                        }
                        catch (const std::exception& ex)
                        {
                            fogCacheFailed = true;
                            log("DXR keeping direct fog integration: %s", ex.what());
                        }
                    }
                });
                if (!previousLighting) cb.flags &= ~F::Reservoirs;
                prepare(F::Reservoirs, [&]
                {
                    if (reservoirs) return;
                    auto make = [&] { return CreateUavTexture(((texWidth + 1) / 2) * 2, (texHeight + 1) / 2, DXGI_FORMAT_R32_UINT); };
                    auto first = make();
                    previousReservoirs = make();
                    reservoirs.Swap(first);
                });
                // Each half-resolution GI reservoir occupies eight R32 words. Fall back
                // to the original cosine estimator independently of direct-light reuse.
                const bool rasterGi = sceneView && rasterView && frame->Fx.Debug >= 21u &&
                    !(cameraSampling & Protocol::CameraSampling::NoGiReuse) &&
                    !(scene.RasterDisabled() & Protocol::RasterDisable::Reservoirs);
                if ((rasterGi || (surfaceLighting && previousLighting && (cb.flags & F::DiffuseGI))) && !giFailed)
                {
                    if (!giReservoirs)
                    {
                        const UINT w = (texWidth + 1) / 2, h = (texHeight + 1) / 2;
                        try
                        {
                            if (w > 4096 || uint64_t(w) * h * 64 > 160ull * 1024 * 1024)
                                throw std::runtime_error("history exceeds 160 MiB or texture width limit");
                            auto first = CreateUavTexture(w * 4, h * 2, DXGI_FORMAT_R32_UINT);
                            oldGiReservoirs = CreateUavTexture(w * 4, h * 2, DXGI_FORMAT_R32_UINT);
                            giReservoirs.Swap(first);
                            log("DXR GI reservoirs: %.1f MiB", double(w) * h * 64 / 1048576.0);
                        }
                        catch (const std::exception& ex)
                        {
                            giFailed = true;
                            log("DXR GI reservoir fallback: %s", ex.what());
                        }
                    }
                    if (rasterGi && giReservoirs && !raster.guide)
                    {
                        try
                        {
                            auto makeGuide = [&] { return CreateUavTexture((texWidth+1)/2,(texHeight+1)/2,DXGI_FORMAT_R16G16B16A16_FLOAT); };
                            auto current = makeGuide();
                            raster.oldGuide = makeGuide();
                            raster.guide.Swap(current);
                        }
                        catch (const std::exception& ex)
                        {
                            giFailed = true;
                            log("DX12 raster GI guide fallback: %s",ex.what());
                        }
                    }
                    if (!rasterGi && giReservoirs) cb.giMode = lastGi ? RasterGiReuse : RasterGiSeed;
                }
                bool deferred = false;
                if (cb.giMode && !deferredFailed && !(disabled & Protocol::PerfDisable::Deferred))
                {
                    try
                    {
                        deferred = Pipeline(psoDiffuseHits, log, "TraceDiffuseHits", DxrTraceDiffuseHitsShader) &&
                            Pipeline(psoShadeLighting, log, "ShadeLighting", DxrShadeLightingShader);
                    }
                    catch (const std::exception& ex)
                    {
                        deferredFailed = true;
                        log("DXR keeping inline diffuse traversal: %s", ex.what());
                    }
                }
                cb.eyePosition[3] = frame->FogDensity;
                cb.gridOrigin[2] = frame->CloudCover;
                cb.gridOrigin[3] = frame->ScreenGIIntensity;
                if (!frame->LegacyFog && std::isfinite(frame->FogLightDensity))
                    cb.fogLightDensity = std::clamp(frame->FogLightDensity, 0.f, 0.02f);
                if (frame->FogDensity <= 0.0f && cb.fogLightDensity <= 0.0f) cb.flags &= ~F::Fog;
                if (lighting && previousLighting) cb.flags |= 1u << 27; // FlagLightingHistory
                if (resetCache) cb.flags &= ~Protocol::ReflectionFlags::HistoryValid;
                const bool captureLenses = reflections && frame->Fx.Debug == 7u && workList && counters;
                if (captureLenses) cb.flags |= F::Profile;
                if (!workList) cb.flags &= ~(Protocol::ReflectionFlags::Tiles | Protocol::ReflectionFlags::Profile);
                if (!counters) cb.flags &= ~Protocol::ReflectionFlags::Profile;
                if (traceGlass && (cb.flags & Protocol::ReflectionFlags::GlassCull) && !scene.ProjectGlass(cb.glassDepth))
                    cb.flags &= ~Protocol::ReflectionFlags::GlassCull;
                const bool tiled = reflections && (cb.flags & Protocol::ReflectionFlags::Tiles) != 0;
                const bool profile = (cb.flags & Protocol::ReflectionFlags::Profile) != 0;
                if (profile && reflections && (!reportedEnvironment || (profiles == 0 && lastEnvironment != (cb.environment[3] > 0.f))))
                {
                    log("DXR environment input: %s", cb.environment[3] > 0.f ? "colour and radial depth" : "unavailable or disabled");
                    reportedEnvironment = true;
                    lastEnvironment = cb.environment[3] > 0.f;
                }
                const float sharedPressure = frame->EffectPressure;
                const bool pathBudget = !cameraRays && rasterView && sceneView && frame->Fx.Debug == 22u && requested > 0 &&
                    !(scene.RasterDisabled() & Protocol::RasterDisable::Adaptive) &&
                    raster.windowMode == frame->Fx.Debug && raster.window.options == scene.RasterDisabled() &&
                    raster.window.perf == disabled && raster.window.epoch == frame->SceneEpoch &&
                    raster.window.width == width && raster.window.height == height && raster.window.budget > 0;
                cb.budgetPressure = (std::max)(sceneView && rasterView ? (pathBudget ? raster.pressure : 0.f) : pressure, sharedPressure);
                if (tiled && cb.budgetPressure > 0 && !lastPressure) cb.flags &= ~Protocol::ReflectionFlags::HistoryValid;
                lastPressure = cb.budgetPressure > 0;
                const bool reuse = (cb.flags & Protocol::ReflectionFlags::Adaptive) || cb.budgetPressure > 0;
                auto quantize = [](float x) { return std::isfinite(x) ? uint32_t(int(std::clamp(x, -10000.f, 10000.f) * 32.f)) : 0u; };
                cb.qualityFlags = frame->Fx.Paint.DisabledQuality;
                SceneExtras extras{};
                extras.billboardCount = cameraRays ? raster.billboardCount : 0u;
                extras.interiorFactor = std::clamp(frame->InteriorFactor, 0.0f, 1.0f);
                extras.dofFocus = (std::max)(frame->DofFocus, 0.0f);
                extras.dofStrength = std::clamp(frame->DofStrength, 0.0f, 1.0f);
                extras.postFxGrade[0] = std::clamp(frame->PostFxGrade[0], -1.0f, 1.0f);
                extras.postFxGrade[1] = frame->PostFxGrade[1] > 0.001f ? std::clamp(frame->PostFxGrade[1], 0.5f, 2.0f) : 1.0f;
                extras.postFxGrade[2] = frame->PostFxGrade[2] > 0.001f ? std::clamp(frame->PostFxGrade[2], 0.0f, 1.5f) : 0.14f;
                extras.postFxGrade[3] = std::clamp(frame->PostFxGrade[3], 0.0f, 1.0f);
                const bool hasTint = frame->PostFxScreen[0] > 0.001f || frame->PostFxScreen[1] > 0.001f || frame->PostFxScreen[2] > 0.001f;
                extras.postFxScreen[0] = hasTint ? std::clamp(frame->PostFxScreen[0], 0.2f, 2.0f) : 1.0f;
                extras.postFxScreen[1] = hasTint ? std::clamp(frame->PostFxScreen[1], 0.2f, 2.0f) : 1.0f;
                extras.postFxScreen[2] = hasTint ? std::clamp(frame->PostFxScreen[2], 0.2f, 2.0f) : 1.0f;
                extras.postFxScreen[3] = std::clamp(frame->PostFxScreen[3], 0.0f, 1.0f);
                if (deferred && !(cb.qualityFlags & 33554432u))
                {
                    if (!receivers && !receiverFailed)
                    {
                        try
                        {
                            const UINT bytes = ((texWidth+1)/2) * ((texHeight+1)/2) * 24u;
                            receivers = MakeBuffer(bytes);
                            log("DXR prepared receivers %.1f MiB", double(bytes)/1048576.0);
                        }
                        catch (const std::exception& ex)
                        {
                            receiverFailed = true;
                            log("DXR receiver fallback: %s", ex.what());
                        }
                    }
                    if (!receivers) cb.qualityFlags |= 33554432u;
                }
                if (cb.qualityFlags != lastQualityFlags) cb.flags &= ~F::HistoryValid;
                cb.cacheEpoch = cb.qualityFlags * 0x9e3779b9u ^ quantize(cb.sunIntensity) ^ (quantize(cb.ambientScale) << 16);
                for (int i = 0; i < 3; ++i)
                    cb.cacheEpoch = cb.cacheEpoch * 16777619u + quantize(cb.sunDirection[i]) +
                        257u * quantize(cb.sunColor[i]) + 65537u * quantize(cb.ambientColor[i]);
                cb.cacheEpoch = cb.cacheEpoch * 16777619u + quantize(cb.wetness) + 257u * quantize(frame->NightEmission);
                if (reuse && cb.cacheEpoch == lastLightingEpoch) cb.flags |= 1u << 31;
                if (!diffuse) cb.flags &= ~Protocol::ReflectionFlags::HasDiffuse;
                if (scene.HasEmissive())
                {
                    cb.flags |= Protocol::ReflectionFlags::HasEmissive;
                    std::memcpy(cb.emission, scene.Emission(), sizeof(cb.emission));
                }
                const auto sampling = cb.flags & (Protocol::ReflectionFlags::Adaptive | Protocol::ReflectionFlags::RoughRays |
                    Protocol::ReflectionFlags::FastChecker | Protocol::ReflectionFlags::Tiles | Protocol::ReflectionFlags::Budget |
                    Protocol::ReflectionFlags::Reflections | Protocol::ReflectionFlags::Lighting |
                    Protocol::ReflectionFlags::ScreenAO | Protocol::ReflectionFlags::ScreenGI | F::Reservoirs | F::Probes | F::Fog);
                if (!hasHistory || lastFrame + 1u != frame->FrameIndex || sampling != lastSampling)
                    cb.flags &= ~Protocol::ReflectionFlags::HistoryValid;
                // Only the same shared glass output from the immediately preceding scene frame.
                if (previousGlass && traceGlass && reuse && (cb.flags & Protocol::ReflectionFlags::HistoryValid) && !resetCache)
                    cb.flags |= ReuseGlass;
                if (!ssr)
                    cb.flags &= ~Protocol::ReflectionFlags::HasSsrMask;
                if (!glassColor || cameraRays)
                    cb.flags &= ~Protocol::ReflectionFlags::HasGlassSceneColor;
                cb.lightCount = (std::min)(frame->LightCount, Protocol::MaxLights);
                cb.storefrontRange = Protocol::StorefrontRange;
                cb.nightEmission = frame->NightEmission;
                cb.emissionBandCount = (std::min)(frame->EmissionBandCount,Protocol::MaxEmissionBands);
                cb.glassRoughness = frame->GlassRoughness;
                // Conservative XY bounds. The shader still tests the exact sphere and spot cone.
                for (int axis = 0; axis < 2; ++axis)
                    cb.gridOrigin[axis] = std::floor(cb.eyePosition[axis] / 24.0f) * 24.0f - 192.0f;
                const bool simulateWaves = cb.waterFlags && (!sceneView || rasterView || frame->Fx.Debug == Protocol::SceneView);
                if (simulateWaves)
                    cb.rippleCount = ripples.Prepare(scene, cb.eyePosition, cb.gridOrigin, frame->WaterTimeMs,
                        sceneView ? resetCache : !(cb.waterHistory & 1u) || !(cb.flags & F::HistoryValid), frame->Fx);
                const bool volumes = cameraRays && !(scene.RasterDisabled() & Protocol::RasterDisable::ReceiverGrid);
                const bool limitEmitters = cameraRays && frame->Fx.Debug==21u &&
                    !(scene.RasterDisabled() & Protocol::RasterDisable::FarEmitters);
                const bool census = cameraRays && ((frame->Flags & F::Profile) || cb.frame%60u == 0u);
                const bool useLampMaps=rasterPrimary && !(cameraSampling & Protocol::CameraSampling::Reference) &&
                    !(scene.RasterDisabled() & Protocol::RasterDisable::HybridMaps);
                if (volumes && cb.lightCount && (census || useLampMaps))
                    scene.Receivers(raster.receivers,cb.eyePosition);
                else raster.receivers.valid=false;
                // Keep independent camera feedback separate from the reflection
                // allowance that also controls glass layers and volumetrics.
                const float cameraTarget = cameraRays && !(cameraSampling & Protocol::CameraSampling::Reference) &&
                    !(scene.RasterDisabled() & Protocol::RasterDisable::Adaptive) && frame->CameraBudgetMs <= 100u ?
                    float(frame->CameraBudgetMs) : 0.f;
                const UINT requiredBytes = WorldCacheBytes + ((pathPolicy.study & StudyStorage) ? StudyBytes : 0u);
                const bool storageReady = !(pathPolicy.study & (StudyStorage|StudyNeural)) ||
                    (raster.worldCache && raster.worldBytes >= requiredBytes &&
                        (scene.RasterDisabled() & Protocol::RasterExperiment::WorldCache));
                const auto policy = storageReady && cameraRays && (frame->Fx.Debug == 22u || !pathPolicy.Pack()) &&
                    !(cameraSampling & Protocol::CameraSampling::Reference) && pathPolicy.Valid(cameraSampling) ?
                    pathPolicy : Protocol::CameraPathPolicy{};
                const bool sameBudget = cameraTarget > 0 && raster.windowMode == frame->Fx.Debug &&
                    raster.window.cameraRays && raster.window.budget == cameraTarget &&
                    raster.window.width == width && raster.window.height == height &&
                    raster.window.pathPolicy == policy &&
                    raster.window.sampling == cameraSampling && raster.window.domains == samplingDomains &&
                    raster.window.options == scene.RasterDisabled() && raster.window.perf == disabled &&
                    raster.window.epoch == frame->SceneEpoch;
                const UINT cameraLevel = sameBudget ? raster.cameraBudget.level : 0u;
                const bool rasterConsecutive = sceneView && rasterView && !resetCache && (frame->Flags & F::HistoryValid) &&
                    raster.lastQuality == cb.qualityFlags && raster.lastPerf == disabled &&
                    raster.lastCameraTarget == cameraTarget &&
                    raster.lastPathPolicy == policy &&
                    raster.lastSampling == cameraSampling && raster.lastDomains == samplingDomains &&
                    raster.lastMode == frame->Fx.Debug && raster.lastDisabled == scene.RasterDisabled() &&
                    raster.lastFrame+1u == cb.frame && raster.lastWidth == width && raster.lastHeight == height;
                const bool worldCache = cameraRays && raster.worldCache &&
                    (scene.RasterDisabled() & Protocol::RasterExperiment::WorldCache);
                const bool hybrid = sceneView && cameraRays && frame->Fx.Debug == 21u;
                const bool hashLighting = hybrid || worldCache || rasterGi || reuse || reflections || cb.giMode || (cb.flags & F::Probes);
                // DiffuseRevision also keys the film cache when diffuse reuse is disabled.
                const bool trackIrradiance = (cameraSampling & (ConfidenceCache|ReferenceFrame)) == ConfidenceCache;
                const bool fineGrid = hybrid ? !(scene.RasterDisabled() & Protocol::RasterDisable::HybridGI) :
                    frame->Fx.Debug == 22u && (cameraLevel > 0 || trackIrradiance);
                auto* fine = worldCache && fineGrid ? &raster.irradiance[cb.frame&1u] : nullptr;
                if (!fine) raster.haveIrradiance = false;
                if (fine) *fine = {};
                const bool localLights = fine && (cameraLevel > 0 || trackIrradiance);
                HeightMasks heights{};
                UINT farGuides=0,signGuides=0,windowCount=0;
                if (lighting && (cb.flags & F::Emissive))
                {
                    for (unsigned j = 0; j < Protocol::MaxWindows; ++j)
                    {
                        const auto& w = frame->Windows[j];
                        if (!w.TextureSlot) break;
                        cb.windows[j] = w;
                        ++windowCount;
                        if (volumes) heights.Add(w.Center[2]-cb.eyePosition[2],w.HalfHeight+8.f,9,j);
                        auto edge = [&](int axis, float sign) {
                            const float radius = std::abs(w.Axis[axis]) + 8.0f;
                            return int(std::floor((w.Center[axis] + sign*radius - cb.gridOrigin[axis]) / 24.0f));
                        };
                        for (int y = (std::max)(0, edge(1,-1)); y <= (std::min)(15, edge(1,1)); ++y)
                            for (int x = (std::max)(0, edge(0,-1)); x <= (std::min)(15, edge(0,1)); ++x)
                                cb.windowMasks[y*16+x] |= 1u << j;
                    }
                }
                if ((cb.flags & F::Emissive) && scene.HasEmissive())
                {
                    // Rank by apparent size and active intensity. Unselected signs still use cosine sampling.
                    const auto& signs = scene.Signs();
                    const auto signGain = [&](const auto& b) {
                        const auto* draw = b.draw && b.draw <= Protocol::MaxEmissiveDraws ? &cb.emission[b.draw - 1] : nullptr;
                        return (draw && draw->Active ? draw->Strength : b.strength) * (b.night ? cb.nightEmission : 1.0f);
                    };
                    nee.Prepare(scene, cb.gridOrigin, cb.eyePosition[2], signGain,limitEmitters);
                    std::vector<std::pair<float, size_t>> ranked;
                    auto visitCells = [&](const auto& b, auto visit) {
                        auto edge = [&](int a, float side) {
                            return int(std::floor((b.center[a] + side * (16.0f + b.radius) - cb.gridOrigin[a]) / 24.0f));
                        };
                        for (int y = (std::max)(0, edge(1,-1)); y <= (std::min)(15, edge(1,1)); ++y)
                            for (int x = (std::max)(0, edge(0,-1)); x <= (std::min)(15, edge(0,1)); ++x)
                                visit(y*16+x);
                    };
                    for (size_t j = 0; j < signs.size(); ++j)
                    {
                        const auto& b = signs[j];
                        const float gain = signGain(b);
                        float d2 = 0;
                        for (int a = 0; a < 3; ++a)
                        {
                            const float d = b.center[a] - cb.eyePosition[a];
                            d2 += d*d;
                        }
                        if (gain > 0 && d2 < 125.0f * 125.0f)
                            ranked.emplace_back(-(std::min)(gain, 8.0f) * b.radius*b.radius / (1.0f + d2), j);
                        if (!(gain > 0) || !b.draw) continue;
                        // Age cached indirect light locally as an animated atlas changes frames.
                        uint32_t phase = 0;
                        if (b.draw && b.draw <= Protocol::MaxEmissiveDraws && cb.emission[b.draw - 1].Active)
                        {
                            phase = b.texture;
                            const auto& draw = cb.emission[b.draw - 1];
                            auto hash = [&](float f) {
                                uint32_t bits;
                                std::memcpy(&bits, &f, sizeof(bits));
                                phase = (phase ^ bits) * 16777619u;
                            };
                            for (float f : draw.U) hash(f);
                            for (float f : draw.V) hash(f);
                            hash(draw.Strength);
                        }
                        if (phase)
                        {
                            visitCells(b, [&](int cell) { cb.cellKeys[cell] += phase; });
                            // Budgeted cameras replace the coarse lighting hash with
                            // local sources. Include the atlas phase before that split.
                            if (localLights)
                                fine->AddEmitter(b.center[0]-cb.gridOrigin[0],b.center[1]-cb.gridOrigin[1],b.radius,phase);
                        }
                    }
                    // Preserve surface emission. Bound only explicit proposals,
                    // separately from the analytic local-light array.
                    if (limitEmitters) std::sort(ranked.begin(),ranked.end());
                    else std::partial_sort(ranked.begin(),ranked.begin()+(std::min)(size_t(32),ranked.size()),ranked.end());
                    for (const auto& candidate:ranked)
                    {
                        if (signGuides==32) break;
                        const auto& b = signs[candidate.second];
                        const bool distantGuide=std::abs(b.center[2]-cb.eyePosition[2])>24.f+b.radius;
                        if (limitEmitters && distantGuide && farGuides>=4) continue;
                        farGuides+=distantGuide;
                        const UINT j=signGuides++;
                        if (volumes) heights.Add(b.center[2]-cb.eyePosition[2],16.f+b.radius,8,j);
                        std::memcpy(cb.signCenters[j], b.center, sizeof(b.center));
                        std::memcpy(cb.signExtents[j], b.extent, sizeof(b.extent));
                        cb.signCenters[j][3] = b.radius;
                        cb.signExtents[j][3] = (std::min)(8.0f, signGain(b));
                        visitCells(b, [&](int cell) { cb.signMasks[cell] |= 1u << j; });
                    }
                }
                else nee.Clear();
                // Keep the closest visible apertures independent of the lighting spheres.
                // A fill or a huge distant floodlight must not crowd out nearby headlights.
                std::pair<float, uint32_t> lamps[Protocol::MaxLights];
                auto cell = [&](const Protocol::Light& light, int axis, float delta)
                {
                    const float v = (light.Position[axis] + delta - cb.gridOrigin[axis]) / 24.0f;
                    return int(std::clamp(std::floor(v), -1.0f, 16.0f));
                };
                FogGuides fog{};
                fog.instances = scene.PlacedInstances();
                fog.enabled = (cb.flags & F::Fog) && !(disabled & Protocol::PerfDisable::FogLights);
                fog.cache = (cb.flags & F::Fog) && !frame->LegacyFog && fogCells;
                if (fog.cache)
                {
                    fog.cloud = frame->FogCloud;
                    // A clear or uniformly overcast deck needs no per-sample
                    // projection or bilinear lookup on either queue.
                    const auto& shade = fog.cloud.Shade;
                    if (fog.cloud.InvStep[0] > 0.f && std::all_of(shade + 1, shade + 64,
                        [&](uint8_t v) { return v == shade[0]; }))
                    {
                        cb.fogUniformTransmission = 1.f - float(shade[0]) / 255.f;
                        fog.cloud.InvStep[0] = -1.f;
                    }
                }
                if (fog.cache && (rasterConsecutive || (cb.flags & F::HistoryValid)) && lastFogSlices > 0.f)
                {
                    std::memcpy(fog.previousEye, waterEye, sizeof(fog.previousEye));
                    fog.previousSlices = lastFogSlices;
                }
                const auto finishFog = [&]
                {
                    if (fog.cache) fogCells.Swap(oldFogCells);
                    lastFogSlices = fog.cache ? 32.f - 4.f * std::nearbyint(4.f * std::clamp(cb.budgetPressure, 0.f, 1.f)) : 0.f;
                    std::memcpy(waterEye, cb.eyePosition, sizeof(waterEye));
                };
                uint32_t lampCount = 0;
                for (uint32_t i = 0; i < cb.lightCount; ++i)
                {
                    const auto& l = frame->Lights[i];
                    const float r = l.InverseRadius > 0.0f ? 1.0f / l.InverseRadius : 1e20f;
                    uint32_t fogSlabs = 0;
                    if (fog.enabled && !(l.Flags & Protocol::LightFlags::Fill))
                    {
                        fog.anyLamp = 1;
                        const auto bit = 1u << (i % 32);
                        fog.height[8][i / 32] |= bit;
                        // Widen each 12 m slab at its boundaries. Preserve the
                        // shader's exact sphere and spot tests for candidates.
                        const float z = l.Position[2] - cb.eyePosition[2];
                        // The paired headlamp offsets are horizontal. Both
                        // apertures use the same spot falloff in height.
                        const float reach = (l.Flags & Protocol::LightFlags::Spot) ? r * 0.651f : r;
                        for (unsigned h = 0; h < 8; ++h)
                            if (std::abs(z - (12.f * h - 42.f)) <= reach + 6.05f)
                            {
                                fog.height[h][i / 32] |= bit;
                                fogSlabs |= 1u << (24u + h);
                            }
                    }
                    if (l.Flags & Protocol::LightFlags::Emergency)
                    {
                        cb.flashWords |= 1u << (i / 32);
                        cb.flashMasks[i / 32] |= 1u << (i % 32);
                    }
                    if (l.Flags & Protocol::LightFlags::Lamp)
                    {
                        const float dx = l.Position[0] - cb.eyePosition[0], dy = l.Position[1] - cb.eyePosition[1];
                        const float dz = l.Position[2] - cb.eyePosition[2];
                        const float scale = (l.Flags & Protocol::LightFlags::Emergency) ? 0.25f : 1.0f;
                        lamps[lampCount++] = { (dx*dx + dy*dy + dz*dz) * scale, i };
                    }
                    const float radius = r + ((l.Flags & Protocol::LightFlags::Spot) ? std::max(0.f,l.HalfSpacing) : 0.f);
                    if (volumes) heights.Add(l.Position[2]-cb.eyePosition[2],radius,0,i);
                    const int x0 = (std::max)(0, cell(l, 0, -radius)), x1 = (std::min)(15, cell(l, 0, radius));
                    const int y0 = (std::max)(0, cell(l, 1, -radius)), y1 = (std::min)(15, cell(l, 1, radius));
                    uint32_t lightKey = quantize(l.InverseRadius) ^ (l.Flags & ~Protocol::LightFlags::VolumeMask) ^ (quantize(l.HalfSpacing)*0x9e3779b9u) ^
                        (quantize(l.InnerCos) << 8) ^ (quantize(l.OuterCos) << 16);
                    if (hashLighting || traceWater)
                        for (int j = 0; j < 3; ++j)
                            lightKey = lightKey * 16777619u + quantize(l.Position[j]) + quantize(l.Color[j]) * 257u +
                                quantize(l.Direction[j]) * 65537u;
                    if (localLights)
                        fine->AddLight(l.Position[0]-cb.gridOrigin[0],l.Position[1]-cb.gridOrigin[1],radius,lightKey);
                    for (int y = y0; y <= y1; ++y)
                        for (int x = x0; x <= x1; ++x)
                        {
                            const int index = y * 16 + x;
                            cb.masks[index][i / 32] |= 1u << (i % 32);
                            cb.windowMasks[index] |= fogSlabs;
                            if (l.Flags & Protocol::LightFlags::Emergency)
                                cb.windowMasks[index] |= 1u << (16u + i / 32u);
                            if (hashLighting || traceWater) cb.cellKeys[index] += lightKey * 0x85ebca6bu;
                        }
                }
                if (lampCount > 64)
                {
                    std::nth_element(lamps, lamps + 64, lamps + lampCount);
                    lampCount = 64;
                }
                // Empty aperture list even when the frame has other local lights.
                if (!lampCount) cb.lampIndices[0] = UINT32_MAX;
                for (uint32_t j = 0; j < lampCount; ++j)
                {
                    cb.lampIndices[j] = lamps[j].second;
                    const auto& l = frame->Lights[lamps[j].second];
                    // Include both sides of a shared headlight beam and the edge of the luminous disk.
                    const float margin = l.HalfSpacing + 0.4f;
                    const int x1 = (std::min)(15, cell(l, 0, margin)), y1 = (std::min)(15, cell(l, 1, margin));
                    for (int y = (std::max)(0, cell(l, 1, -margin)); y <= y1; ++y)
                        for (int x = (std::max)(0, cell(l, 0, -margin)); x <= x1; ++x)
                            cb.lampMasks[y * 16 + x][j / 32] |= 1u << (j % 32);
                }
                const UINT beforeGeometry=raster.geometryChanges, beforeMotion=raster.motionChanges;
                uint32_t geometryKeys[256]{}, movingKeys[256]{};
                if (hashLighting)
                {
                    scene.StaticKeys(cb.gridOrigin,geometryKeys);
                    scene.HashCasters(cb.gridOrigin,movingKeys,fine,trackIrradiance);
                    const bool compare = cameraRays && !std::memcmp(lastGridXY,cb.gridOrigin,sizeof(lastGridXY));
                    for (UINT i=0;i<256;++i)
                    {
                        if (compare)
                        {
                            raster.geometryChanges += geometryKeys[i] != raster.geometryKeys[i];
                            raster.motionChanges += movingKeys[i] != raster.movingKeys[i];
                            raster.lightChanges += cb.cellKeys[i] != raster.lightKeys[i];
                        }
                        raster.geometryKeys[i] = geometryKeys[i];
                        raster.movingKeys[i] = movingKeys[i];
                        raster.lightKeys[i] = cb.cellKeys[i];
                        cb.cellKeys[i] ^= geometryKeys[i]*0x85ebca6bu;
                        if (fine) raster.baseCells[i] = localLights ? geometryKeys[i]*0x85ebca6bu : cb.cellKeys[i];
                        cb.cellKeys[i] ^= movingKeys[i]*0x9e3779b9u;
                    }
                    if (fine)
                    {
                        const bool aligned = compare && raster.haveIrradiance && rasterConsecutive;
                        raster.fineChanges += fine->Combine(raster.baseCells,aligned ? &raster.irradiance[(cb.frame^1u)&1u] : nullptr);
                        raster.fineFrames += aligned;
                        const auto& upload = trackIrradiance ?
                            raster.irradianceHistory.Update(cb.frame,raster.irradiance,
                                raster.haveIrradiance && rasterConsecutive,
                                cb.gridOrigin[0]-lastGridXY[0],cb.gridOrigin[1]-lastGridXY[1]) : *fine;
                        raster.haveIrradiance = true;
                        std::memcpy(static_cast<uint8_t*>(mappedConstants)+slot*ConstantStride+IrradianceOffset,
                            &upload,sizeof(upload));
                    }
                }
                // b0 fills 64 KiB. Reserve the top bit for one-frame reuse,
                // comparing the full hashes before packing the shader keys.
                const bool trackCells = surfaceLighting && fastLighting && reuse && (cb.flags & F::DiffuseGI)
                    && !(cb.qualityFlags & 1048576u);
                const bool compareCells = trackCells && haveCellKeys && !resetCache && (cb.flags & F::HistoryValid)
                    && (cb.flags & 0x80000000u) && !std::memcmp(lastGridXY, cb.gridOrigin, sizeof(lastGridXY));
                for (unsigned i = 0; i < 256; ++i)
                {
                    const uint32_t key = cb.cellKeys[i];
                    const bool stable = compareCells && key == lastCellKeys[i];
                    lastCellKeys[i] = key;
                    cb.cellKeys[i] = (key & 0x7fffffffu) | (stable ? 0x80000000u : 0u);
                }
                std::memcpy(lastGridXY, cb.gridOrigin, sizeof(lastGridXY));
                haveCellKeys = false;
                if (cb.lightCount)
                    std::memcpy(cb.lights, frame->Lights, cb.lightCount * sizeof(Protocol::Light));
                // Both reservoirs refer to the same previous frame's lamp ranking.
                const bool useReservoirs = lighting && surfaceLighting && previousLighting && (cb.flags & F::Reservoirs);
                const bool directHistory = cameraRays && raster.directHistory[0] &&
                    !(scene.RasterDisabled() & Protocol::RasterDisable::Reservoirs);
                const bool trackLights = useReservoirs || fog.cache || directHistory;
                if (!trackLights || (!directHistory && !fog.previousSlices && !(cb.flags & F::HistoryValid))) lightHistory.Reset();
                if (trackLights) lightHistory.Prepare(cb.lights, cb.lightCount, cb.previousToCurrent);
                cb.probeHistory = lighting && probeReady && (cb.flags & F::Probes) && (cb.flags & F::HistoryValid) && !resetCache;
                const uint32_t cloudEpoch = cb.cacheEpoch ^ (quantize(frame->CloudCover)*0x9e3779b9u);
                if (rasterView && sceneView)
                {
                    const auto options = scene.RasterDisabled();
                    const bool consecutive = rasterConsecutive;
                    cb.giMode = consecutive ? RasterHistoryValid : 0u;
                    if (rasterGi && !giFailed && giReservoirs && raster.guide)
                        cb.giMode |= consecutive ? RasterGiReuse : RasterGiSeed;
                    if (frame->Fx.Debug >= 21u && raster.filter && !(options & Protocol::RasterDisable::Spatial)) cb.giMode |= RasterSpatial;
                    if (!(options & Protocol::RasterDisable::Adaptive)) cb.giMode |= RasterAdaptive;
                    if (!(options & Protocol::RasterDisable::StaticHistory)) cb.giMode |= RasterStaticHistory;
                    // PrepareBounce can produce mixed lengths only in adaptive PT
                    // below the saturation point of its pressure smoothstep.
                    const bool mixedLengths = !cameraRays && frame->Fx.Debug == 22u && (cb.giMode & RasterAdaptive) && cb.budgetPressure < 0.95f;
                    if (cameraRays && !(options & Protocol::RasterDisable::BounceCache)) cb.giMode |= RasterBounceCache;
                    if (worldCache) cb.giMode |= RasterWorldCache;
                    if (raster.fastDiffuse) cb.giMode |= RasterFastDiffuse;
                    if (frame->Fx.Debug >= 21u && (options & Protocol::RasterExperiment::DemodFilter))
                    {
                        if (!(policy.study & StudyNoDemod)) cb.giMode |= RasterDemod;
                        if ((cb.giMode & RasterSpatial) && raster.filterWide)
                        {
                            cb.giMode |= RasterWideFilter;
                            if (raster.filterFinal && raster.filterScratch && raster.moments[0])
                                cb.giMode |= RasterFinalFilter;
                        }
                    }
                    if (rasterPrimary && raster.count > 0) cb.giMode |= RasterPrimary;
                    if (raster.exportGuides && raster.diffuseAlbedo && raster.specularAlbedo && raster.normalRoughness)
                        cb.giMode |= RasterExportGuides;
                    if (frame->Fx.Debug >= 21u && (options & Protocol::RasterExperiment::PostFx) &&
                        raster.postFxExtract && raster.postFxCombine)
                        cb.giMode |= RasterPostFx;
                    if (hudOverlay)
                        cb.giMode |= RasterHud;
                    if (frame->Fx.Debug >= 21u && !(options & Protocol::RasterExperiment::NoClouds) &&
                        raster.cloudVolume && raster.skyCloudLut && raster.renderClouds &&
                        raster.cloudBaseVol && raster.cloudDetailVol && raster.skyCloudLutTex &&
                        raster.skyTransmittanceLut && raster.cloudsHistory[0])
                        cb.giMode |= RasterClouds;
                    const bool multiple = frame->Fx.Debug == 22u && (cameraRays || mixedLengths || !(cb.giMode & RasterAdaptive));
                    if (multiple ? raster.useWave : raster.useCompact)
                    {
                        cb.giMode |= RasterCompact;
                        if (multiple) cb.giMode |= RasterWavefront;
                    }
                    else if (!(options & Protocol::RasterDisable::BounceQueue) &&
                        (mixedLengths || (options & Protocol::RasterExperiment::ForceQueue)))
                        cb.giMode |= RasterTileQueue;
                    if (directHistory) cb.giMode |= RasterDirectHistory;
                    if (cameraRays && raster.billboardMasks && extras.billboardCount) cb.giMode |= RasterParticleBins;
                    if (raster.nrdReady && !(policy.study & StudyFallback) && (cb.giMode & RasterSpatial) && (cb.giMode & RasterCompact))
                        cb.giMode |= RasterNrd;
                    // Optional pipelines may become ready between frames.
                    // Their histories must start with the correct channel layout.
                    constexpr UINT historyLayout = RasterCompact | RasterClouds | RasterNrd | RasterDirectHistory |
                        RasterFinalFilter | RasterSpatial | RasterPrimary | RasterWavefront;
                    if ((cb.giMode ^ raster.lastGiMode) & historyLayout)
                    {
                        cb.giMode &= ~RasterHistoryValid;
                        if (cb.giMode & RasterGiReuse) cb.giMode = (cb.giMode & ~RasterGiMask) | RasterGiSeed;
                    }
                    if (cb.giMode & RasterClouds)
                    {
                        bool resetSky = !(cb.giMode & RasterHistoryValid) || cloudEpoch != raster.cloudEpoch;
                        for (UINT axis=0;axis<3;++axis)
                            resetSky |= std::abs(cb.eyePosition[axis]-raster.cloudEye[axis]) > 8.f;
                        if (resetSky) cb.giMode |= RasterResetSky;
                    }
                    if (cameraRays)
                    {
                        cb.probeHistory = (cb.giMode & RasterHistoryValid) && probeReady && (cb.flags & F::Probes);
                        cb.cacheEpoch = cloudEpoch;
                        raster.resets += !(cb.giMode & RasterHistoryValid);
                    }
                    if (cameraRays && color && depth && !(options & Protocol::RasterExperiment::NoClouds))
                        cb.giMode |= RasterBackground;
                    if (cameraRays && diffuse && depth)
                    {
                        cb.giMode |= RasterDecalLayer;
                        if (specular) cb.giMode |= RasterDecalGloss;
                    }
                    if (cameraRays && glassColor && depth) cb.giMode |= RasterEffectLayer;
                    if (cameraRays && normal && depth)
                    {
                        cb.giMode |= RasterCoverageLayer;
                        if (motion) cb.giMode |= RasterLayerMotion;
                    }
                    if (independent) cb.giMode |= RasterIndependent;
                    else if (!(options & Protocol::RasterDisable::Repair)) cb.giMode |= RasterRepair;
                }
                auto hybridInfo = PrepareHybrid(scene,cb,hybrid,cameraRays,useLampMaps,cameraLevel,log);
                if (hybrid && (hybridInfo.features & HybridInfo::GI) && !(scene.RasterDisabled() & Protocol::RasterDisable::DiffuseRate))
                    hybridInfo.features |= HybridDiffuseRate;
                if (hybrid && (hybridInfo.features & HybridInfo::Film) && !(scene.RasterDisabled() & Protocol::RasterDisable::FilmRate))
                    hybridInfo.features |= HybridFilmRate;
                hybridInfo.features |= cameraLevel << HybridPressureShift;
                // Collect a complete census once per window in normal play.
                // Profiling mode counts every frame, including independent PT.
                if (census)
                {
                    hybridInfo.features |= HybridInfo::Census;
                    auto& snapshot=raster.sources[slot];
                    snapshot.lamps.assign(cb.lights,cb.lights+cb.lightCount);
                    std::copy_n(hybridInfo.lights,2,snapshot.selected);
                    snapshot.refresh=hybridInfo.refresh;
                    snapshot.bindings=raster.shadows.lamps.bindings;
                    snapshot.farGuides=farGuides;
                    snapshot.signGuides=signGuides;
                    snapshot.windows=windowCount;
                    snapshot.geometry=raster.geometryChanges-beforeGeometry;
                    snapshot.motion=raster.motionChanges-beforeMotion;
                    for (UINT i=0;i<cb.lightCount;++i)
                    {
                        const auto& light=cb.lights[i];
                        snapshot.reachable[i]=raster.receivers.Reaches(light.Position,
                            1.f/light.InverseRadius+std::abs(light.HalfSpacing));
                    }
                }
                if (volumes)
                {
                    hybridInfo.features |= HybridVolumes;
                    auto* bytes=static_cast<uint8_t*>(mappedConstants)+slot*ConstantStride;
                    std::memcpy(bytes+HeightOffset,&heights,sizeof(heights));
                    static_assert(sizeof(nee.bands)==4096);
                    std::memcpy(bytes+GuideHeightOffset,nee.bands,sizeof(nee.bands));
                }
                const UINT cameraOptions[4] = {hybridInfo.features,cameraSampling,policy.Domains(samplingDomains),policy.Pack()};
                std::memcpy(static_cast<uint8_t*>(mappedConstants) + slot * ConstantStride + HybridOffset,
                    cameraOptions,sizeof(cameraOptions));
                std::memcpy(static_cast<uint8_t*>(mappedConstants)+slot*ConstantStride+SunOffset,
                    raster.shadows.sun.projection,SunBytes);
                auto* frameBytes=static_cast<uint8_t*>(mappedConstants)+slot*ConstantStride;
                const UINT splitMask = cameraRays && sceneView ? raster.split.mask &
                    (1u |
                    ((cb.giMode & RasterCompact) ? 24u : 0u) |
                    ((cb.giMode & RasterWavefront) && policy.depth != 1u ? 2u : 0u) |
                    ((hybridInfo.features & HybridInfo::Film) ? 4u : 0u)) : 0u;
                std::memcpy(frameBytes,&cb,sizeof(cb));
                // Only the GPU copy uses the spare static lamp field. Preserve
                // window dimensions, cinematic IDs and moving beam owners.
                if (hybridInfo.features & HybridInfo::Maps)
                {
                    auto* gpuLights=reinterpret_cast<Protocol::Light*>(frameBytes+offsetof(Constants,lights));
                    for (UINT i=0;i<cb.lightCount;++i)
                        if (!(cb.lights[i].Flags&(Protocol::LightFlags::Window|Protocol::LightFlags::MovingSource|
                            Protocol::LightFlags::Cinematic)))
                            gpuLights[i].Pad[0]=-float(raster.shadows.lamps.bindings[i]);
                }
                if ((disabled & Protocol::PerfDisable::NeeUploads) || uploadedNeeVersion[slot] != nee.DataVersion())
                {
                    std::memcpy(static_cast<uint8_t*>(mappedConstants) + slot * ConstantStride + NeeOffset, &nee.data, sizeof(nee.data));
                    if (mappedNeeTriangles)
                        std::memcpy(static_cast<uint8_t*>(mappedNeeTriangles) + slot * sizeof(nee.triangles), nee.triangles, sizeof(nee.triangles));
                    uploadedNeeVersion[slot] = nee.DataVersion();
                }

                const bool spray = simulateWaves && ripples.PrepareDetails(cb.eyePosition, cb.worldToClip);
                if (simulateWaves)
                    std::memcpy(static_cast<uint8_t*>(mappedConstants) + slot * ConstantStride + DetailsOffset, &ripples.details, sizeof(ripples.details));
                std::memcpy(static_cast<uint8_t*>(mappedConstants) + slot * ConstantStride + SceneExtrasOffset, &extras, sizeof(extras));
                std::memcpy(static_cast<uint8_t*>(mappedConstants) + slot * ConstantStride + MaterialsOffset,
                    &frame->Materials, sizeof(frame->Materials));
                std::memcpy(static_cast<uint8_t*>(mappedConstants) + slot * ConstantStride + ReflectorOffset,
                    mirrorTiles.data(),sizeof(mirrorTiles));
                float heightProfile[4]{};
                if (cameraRays && std::ranges::all_of(frame->HeightFog,[](float x){ return std::isfinite(x); }) &&
                    frame->HeightFog[0] > 0.f && frame->HeightFog[2] > 0.f)
                {
                    std::copy_n(frame->HeightFog,4,heightProfile);
                    // The initial density is common to all primary rays.
                    heightProfile[0] *= std::exp(std::clamp(-heightProfile[1]*cb.eyePosition[2]*heightProfile[3],-60.f,60.f));
                }
                std::memcpy(static_cast<uint8_t*>(mappedConstants) + slot * ConstantStride + HeightFogOffset,
                    heightProfile,sizeof(heightProfile));
                std::memcpy(static_cast<uint8_t*>(mappedConstants) + slot * ConstantStride + SecondaryDistantOffset,
                    frame->SecondaryDistant,sizeof(frame->SecondaryDistant));
                if (SpriteGroups::Enabled(frame->Fx))
                {
                    const auto groups = SpriteGroups::Build(frame->Fx);
                    std::memcpy(static_cast<uint8_t*>(mappedConstants) + slot * ConstantStride + SpriteGroupsOffset,
                        &groups,sizeof(groups));
                }
                if (cameraRays)
                    std::memcpy(static_cast<uint8_t*>(mappedConstants) + slot * ConstantStride + WaterOffset,
                        &scene.WaterMap(), sizeof(Protocol::WaterGrid));
                if (cameraRays)
                    std::memcpy(static_cast<uint8_t*>(mappedConstants) + slot * ConstantStride + NearWaterOffset,
                        &scene.NearWaterMap(), sizeof(Protocol::WaterGrid));
                if (cb.flags & F::Probes)
                    std::memcpy(static_cast<uint8_t*>(mappedConstants) + slot * ConstantStride + GeometryOffset,
                        geometryKeys,sizeof(geometryKeys));
                if (cb.rippleCount)
                    std::memcpy(static_cast<uint8_t*>(mappedConstants) + slot * ConstantStride + RippleOffset, &ripples.data, sizeof(ripples.data));
                const bool useTree = cb.lightCount >= 64;
                if (useTree)
                {
                    LightTree tree{};
                    tree.Build(cb);
                    if (cameraSampling & Protocol::CameraSampling::Tree)
                    {
                        LightProposal proposal{};
                        for (UINT j=0; j<cb.lightCount; ++j) proposal.Add(j,cb.lights[tree.ids[j]]);
                        std::memcpy(static_cast<uint8_t*>(mappedConstants)+slot*ConstantStride+ProposalOffset,
                            &proposal,sizeof(proposal));
                    }
                    std::memcpy(static_cast<uint8_t*>(mappedConstants) + slot * ConstantStride + TreeOffset, &tree, sizeof(tree));
                }
                // Keep a superseded mirror-only allocation until the frame
                // slot retires. Comparison masks only change addressing.
                const bool layers = (rasterView && sceneView && frame->Fx.Debug >= 21u) ||
                    (lighting && hasMirrors);
                const UINT desiredFilm = LayerHistoryLayout::Film(texWidth,texHeight);
                if (layers && cameraRays && layerHistory && !compactLayersOnly && filmCapacity < desiredFilm)
                {
                    try
                    {
                        auto expanded = MakeBuffer(LayerHistoryLayout::Bytes(desiredFilm));
                        retiredLayers[slot].Swap(layerHistory);
                        layerHistory.Swap(expanded);
                        filmCapacity = desiredFilm;
                        log("DXR expanded clearcoat history to %u slots per bank",filmCapacity);
                    }
                    catch (const std::exception& e)
                    {
                        compactLayersOnly = true;
                        log("DXR retaining compact clearcoat history: %s",e.what());
                    }
                }
                if (layers && !layerHistory && !layerHistoryFailed)
                {
                    filmCapacity = cameraRays ? desiredFilm : LayerHistoryLayout::Small;
                    for (;;)
                    {
                        try
                        {
                            layerHistory = MakeBuffer(LayerHistoryLayout::Bytes(filmCapacity));
                            break;
                        }
                        catch (const std::exception& e)
                        {
                            if (filmCapacity == LayerHistoryLayout::Small)
                            {
                                layerHistoryFailed = true;
                                log("DXR reflection layer history unavailable: %s",e.what());
                                break;
                            }
                            compactLayersOnly = true;
                            filmCapacity = LayerHistoryLayout::Small;
                            log("DXR using compact clearcoat history: %s",e.what());
                        }
                    }
                }
                const UINT filmSlots = layerHistory && (cameraSampling & Protocol::CameraSampling::MirrorLayer) ?
                    ((cameraSampling & Protocol::CameraSampling::SmallFilmHistory) ? LayerHistoryLayout::Small : filmCapacity) : 0u;
                const UINT batchPixels = splitMask ? HitQueueLayout::BatchSize(width,height) : width*height;
                const UINT batches = 1u+(width*height-1u)/batchPixels;
                const UINT channel = cameraRays && !raster.exportGuides ? cameraDiagnostic : 0u;
                const UINT splitOptions[4]{splitMask | (channel<<8u),LayerHistoryLayout::Mirrors,filmSlots,batchPixels};
                std::memcpy(frameBytes+SplitOffset,splitOptions,sizeof(splitOptions));
                if (cameraSampling & SobolCamera)
                {
                    const auto point=CameraSobol(cb.frame);
                    std::memcpy(frameBytes+SobolOffset,point.data(),sizeof(point));
                }
                if (cameraSampling & BlueCamera)
                    std::memcpy(frameBytes+BlueOffset,DxrCameraNoise+NoiseFrameOffset(cb.frame),NoiseSliceBytes);
                if (cameraRays && sceneView)
                {
                    const UINT filmList = UINT((hybridInfo.features & HybridInfo::Film) != 0u);
                    const CameraRoute route{width,height,frame->Fx.Debug,splitMask,filmList,filmSlots,
                        cb.giMode & (RasterCompact|RasterWavefront|RasterNrd|RasterPrimary),cameraSampling};
                    if (route != raster.reportedRoute)
                    {
                        raster.reportedRoute = route;
                        ReportCameraStorage(route,batches,desiredFilm,log);
                    }
                }
                const uint32_t options[4] = { reflections && mirrorLayer ? 1u : 0u,
                    surfaceLighting && fastLighting ? 1u : 0u, useTree ? 1u : 0u,
                    (spray ? 1u : 0u) | (layers && layerHistory ? 2u : 0u) | (hasMedia ? 4u : 0u) };
                std::memcpy(static_cast<uint8_t*>(mappedConstants) + slot * ConstantStride + OptionsOffset, options, sizeof(options));
                auto* effects = static_cast<uint8_t*>(mappedConstants) + slot * ConstantStride + EffectsOffset;
                std::memcpy(effects, &frame->Fx, sizeof(frame->Fx));
                // Lit camera rays use ordinary emission. Keep reflection
                // overrides off while the optional scene pipeline is pending.
                if (rasterView || frame->Fx.Debug == Protocol::SceneView || (!sceneView && frame->Fx.Debug >= Protocol::SceneView))
                    std::memset(effects + offsetof(Protocol::Effects, Debug), 0, sizeof(frame->Fx.Debug));
                if (simulateWaves)
                    std::memcpy(static_cast<uint8_t*>(mappedConstants) + slot * ConstantStride + EffectsOffset + sizeof(frame->Fx),
                        &ripples.surface, sizeof(ripples.surface));
                DxrScene::Scene::VisibilityGrid visibility;
                if (disabled & Protocol::PerfDisable::EmptySegments)
                {
                    visibility = {};
                    visibility.uncertain = 3u;
                }
                else scene.FillVisibility(visibility, cb.eyePosition);
                std::memcpy(static_cast<uint8_t*>(mappedConstants) + slot * ConstantStride + VisibilityOffset, &visibility, sizeof(visibility));
                if (fog.anyLamp)
                    for (unsigned i = 0; i < 256; ++i)
                    {
                        unsigned words = 0;
                        for (unsigned w = 0; w < 8; ++w)
                            if (cb.masks[i][w] & fog.height[8][w]) words |= 1u << w;
                        fog.words[i / 4] |= words << (8 * (i % 4));
                    }
                std::memcpy(static_cast<uint8_t*>(mappedConstants) + slot * ConstantStride + FogOffset, &fog, sizeof(fog));
                EmissionHistory changes{};
                MapEmitters(cb, lampCount, changes);
                const bool sunGrid = surfaceLighting && blockers && (cb.flags & F::SunShadows) && cb.sunIntensity > 0 &&
                    !(cb.qualityFlags & 4194304u) && !(disabled & Protocol::PerfDisable::Blockers);
                const bool rasterLights = sceneView && rasterView && frame->Fx.Debug >= 21u;
                // Each resolution has ten words per cluster plus a header.
                // Only the outer level owns the separate four-word sun hints.
                const UINT lightGridSlices = (disabled & Protocol::PerfDisable::SparseLights) ? 64u :
                    (cb.lightCount >= 16u ? 16u : 8u);
                bool skipLightGridDispatch = false;
                uint64_t curLightGridHash = 0;
                if (!gridFailed && (!sceneView || rasterLights) &&
                    (sunGrid || (cb.lightCount >= 8 && (rasterLights || reflections || (cb.flags & F::DiffuseGI)))) &&
                    !(disabled & Protocol::PerfDisable::LightGrid))
                {
                    try
                    {
                        if (Pipeline(psoBuildGrid, log, "BuildLightGrid", DxrBuildLightGridShader))
                        {
                            if (!lightGrid) lightGrid = MakeBuffer(32 * 32 * 8 * (2 * 11 + 4) * sizeof(uint32_t));
                            // State 1 clears the two hint words. State 2 keeps only
                            // triangle candidates, never a previous visibility result.
                            const bool history = rasterLights ? (cb.giMode & RasterHistoryValid) != 0 : (cb.flags & F::HistoryValid) != 0;
                            const bool retain = gridReady && !resetCache && history &&
                                !(disabled & Protocol::PerfDisable::Blockers) &&
                                gridAnchor[0] == cb.gridOrigin[0] && gridAnchor[1] == cb.gridOrigin[1] &&
                                std::abs(gridAnchor[2] - cb.eyePosition[2]) < 4.f;
                            if (scene.PlacedInstances())
                            {
                                changes.gridState = retain ? 2u : 1u;
                                curLightGridHash = 14695981039346656037ull ^ cb.lightCount;
                                auto mixGrid = [&](uint32_t word) { curLightGridHash = (curLightGridHash ^ word) * 1099511628211ull; };
                                mixGrid(cb.qualityFlags & (67108864u | 4194304u));
                                mixGrid(disabled & Protocol::PerfDisable::SparseLights);
                                mixGrid(unsigned(volumes));
                                for (uint32_t li = 0; li < cb.lightCount; ++li)
                                {
                                    const auto& l = cb.lights[li];
                                    const uint32_t words[] = {
                                        std::bit_cast<uint32_t>(l.Position[0]),
                                        std::bit_cast<uint32_t>(l.Position[1]),
                                        std::bit_cast<uint32_t>(l.Position[2]),
                                        std::bit_cast<uint32_t>(l.InverseRadius),
                                        std::bit_cast<uint32_t>(l.Direction[0]),
                                        std::bit_cast<uint32_t>(l.Direction[1]),
                                        std::bit_cast<uint32_t>(l.Direction[2]),
                                        std::bit_cast<uint32_t>(l.Color[0]),
                                        std::bit_cast<uint32_t>(l.Color[1]),
                                        std::bit_cast<uint32_t>(l.Color[2]),
                                        l.Flags & ~Protocol::LightFlags::VolumeMask,
                                        std::bit_cast<uint32_t>(l.HalfSpacing),
                                        std::bit_cast<uint32_t>(l.OuterCos)
                                    };
                                    for (uint32_t w : words)
                                        mixGrid(w);
                                }
                                // Hints tolerate small vertical shifts. Cluster masks do not.
                                if (retain && gridAnchor[2] == cb.eyePosition[2] &&
                                    lastLightGridHash != 0 && curLightGridHash == lastLightGridHash)
                                    skipLightGridDispatch = true;
                            }
                        }
                    }
                    catch (const std::exception& ex)
                    {
                        gridFailed = true;
                        log("DXR keeping original light lists: %s", ex.what());
                    }
                }
                if (surfaceLighting && blockers && (cb.flags & (F::LocalShadows | F::SunShadows)) && !(disabled & Protocol::PerfDisable::Blockers))
                {
                    changes.blockerCount = scene.PlacedInstances();
                    changes.reuseBlockers = blockersValid && (cb.flags & F::HistoryValid);
                }
                if (reflections && scene.HasEmissive())
                    DxrScene::MapEmissionControls(scene.ControlledEmitters(),frame->Fx,
                        (cb.flags & F::HistoryValid) != 0,previousLenses,changes.lenses);
                else
                    previousLenses = {};
                std::memcpy(static_cast<uint8_t*>(mappedConstants) + slot * ConstantStride + HistoryOffset, &changes, sizeof(changes));
                if (!cameraRays && cb.environment[3] > 0.f)
                {
                    TrafficHeights heights;
                    scene.MovingHeights(cb.eyePosition,heights);
                    std::memcpy(static_cast<uint8_t*>(mappedConstants) + slot * ConstantStride + TrafficOffset, heights, sizeof(heights));
                }
                if (cb.tickers.Count)
                {
                    TickerCells cells{};
                    for (uint32_t i = 0; i < (std::min)(cb.tickers.Count, Protocol::MaxTickerRuns); ++i)
                    {
                        const auto& run = cb.tickers.Runs[i];
                        const float pad = (std::max)(0.5f, 3.f * run.RowPitch);
                        auto edge = [&](int axis, bool upper)
                        {
                            const float a = run.Origin[axis];
                            const float b = a + run.Step[axis] * float(run.Range >> 16);
                            const float pos = upper ? (std::max)(a,b) + pad : (std::min)(a,b) - pad;
                            return int(std::floor((pos - cb.gridOrigin[axis]) / 24.f));
                        };
                        for (int y = (std::max)(0, edge(1,false)); y <= (std::min)(15, edge(1,true)); ++y)
                            for (int x = (std::max)(0, edge(0,false)); x <= (std::min)(15, edge(0,true)); ++x)
                                cells[y*16+x][i >> 5] |= 1u << (i & 31u);
                    }
                    std::memcpy(static_cast<uint8_t*>(mappedConstants) + slot * ConstantStride + TickerOffset, cells, sizeof(cells));
                }
                WriteDescriptors(scene, color, depth, normal, specular, ssr, output, traceGlass ? glass : nullptr, glassColor, diffuse, material, water, environment, motion, reactive, nativeOutput, rasterGi && (cb.giMode & RasterGiMask));

                if (glass && !traceGlass) ClearOutput(cmd, glass, 7);
                if (output != nativeOutput && sceneView && (frame->Flags & F::Reflections))
                {
                    ClearOutput(cmd, output, 0);
                    clearedReflection = true;
                }
                const auto address = constantBuffer->GetGPUVirtualAddress() + slot * ConstantStride;
                auto bind = [&](ID3D12GraphicsCommandList* target)
                {
                    target->SetDescriptorHeaps(1, heaps);
                    target->SetComputeRootSignature(rootSig.Get());
                    target->SetComputeRoot32BitConstant(6,0,0);
                    target->SetComputeRootConstantBufferView(0, address);
                    target->SetComputeRootConstantBufferView(3, address + NeeOffset);
                    target->SetComputeRootConstantBufferView(4, address + EffectsOffset);
                    target->SetComputeRootDescriptorTable(1, GpuHandle(0));
                    target->SetComputeRootDescriptorTable(2, GpuHandle(UavBase));
                    target->SetComputeRootDescriptorTable(5, GpuHandle(BindlessBase));
                };
                auto rememberGrid = [&]
                {
                    gridReady = changes.gridState != 0;
                    if (!gridReady) return;
                    lastLightGridHash = curLightGridHash;
                    if (skipLightGridDispatch) return;
                    gridAnchor[0] = cb.gridOrigin[0];
                    gridAnchor[1] = cb.gridOrigin[1];
                    gridAnchor[2] = cb.eyePosition[2];
                };
                auto dispatchGrid = [&]
                {
                    if (!changes.gridState || skipLightGridDispatch) return;
                    UavBarrier(cmd, lightGrid.Get());
                    cmd->SetPipelineState(psoBuildGrid.Get());
                    cmd->Dispatch(4, 4, lightGridSlices);
                    UavBarrier(cmd, lightGrid.Get());
                };
                auto integrate = [&](ID3D12GraphicsCommandList* target)
                {
                    if (!(cb.flags & F::Fog)) return;
                    if (fog.cache) UavBarrier(target, fogCells.Get());
                    target->SetPipelineState(psoFog.Get());
                    target->Dispatch(20, 12, 1);
                    UavBarrier(target, froxels.Get());
                    if (fog.cache) UavBarrier(target, fogCells.Get());
                };
                const UINT computeBase = RasterTicks*FrameSlots+slot*ComputeTicks;
                const bool measureCompute = sceneView && rasterView && queryHeap && asyncFog && asyncFog->ticksPerMs > 0;
                auto computeStamp = [&](ID3D12GraphicsCommandList* target, UINT i)
                {
                    if (measureCompute) target->EndQuery(queryHeap.Get(),D3D12_QUERY_TYPE_TIMESTAMP,computeBase+i);
                };
                auto startAsync = [&](auto prepareVolume)
                {
                    const bool split = sceneView && rasterView && cameraRays && (cb.flags & F::Fog);
                    if (!asyncFog || profile || (disabled & Protocol::PerfDisable::AsyncFog) ||
                        !asyncFog->Prepare(device, slot, split)) return false;
                    auto* target = split ? asyncFog->lightingInputs.Get() : asyncFog->integrate.Get();
                    bind(target);
                    computeStamp(target,0);
                    prepareVolume(target);
                    if (split)
                    {
                        if (FAILED(target->Close()))
                        {
                            asyncFog->integrate->Close();
                            asyncFog->shade->Close();
                            asyncFog->tail->Close();
                            asyncFog->failed = true;
                            return false;
                        }
                        target = asyncFog->integrate.Get();
                        bind(target);
                    }
                    integrate(target);
                    if (measureCompute)
                    {
                        computeStamp(target,4);
                        target->ResolveQueryData(queryHeap.Get(),D3D12_QUERY_TYPE_TIMESTAMP,computeBase,ComputeTicks,
                            raster.readback.Get(),RasterReadbackStride*slot+64u+8u*RasterTicks);
                    }
                    if (SUCCEEDED(target->Close())) return true;
                    if (split) asyncFog->shade->Close();
                    asyncFog->tail->Close();
                    asyncFog->failed = true;
                    return false;
                };
                auto joinAsync = [&]
                {
                    Check(cmd->Close(), "DXR pre-resolve list");
                    asyncFog->pending = true;
                    cmd = asyncFog->split ? asyncFog->shade.Get() : asyncFog->tail.Get();
                    bind(cmd);
                };
                const UINT splitBase = (RasterTicks+ComputeTicks+LampTicks+ProbeTicks)*FrameSlots+SplitTicks*slot;
                const UINT finalBase = (RasterTicks+ComputeTicks+LampTicks+ProbeTicks+SplitTicks)*FrameSlots+FinalTicks*slot;
                // Nested timestamps describe a single contiguous traversal.
                // With multiple batches only publish inclusive parent times.
                const bool measureThreads = batches == 1 && queryHeap && invocationHeap && (frame->Flags & F::Profile);
                auto countThreads = [&](UINT index,bool begin)
                {
                    if (!measureThreads) return;
                    const UINT id=slot*SplitTicks+index;
                    if (begin) cmd->BeginQuery(invocationHeap.Get(),D3D12_QUERY_TYPE_PIPELINE_STATISTICS,id);
                    else cmd->EndQuery(invocationHeap.Get(),D3D12_QUERY_TYPE_PIPELINE_STATISTICS,id);
                };
                auto splitStamp = [&](UINT index)
                {
                    if (batches == 1 && queryHeap && census)
                        cmd->EndQuery(queryHeap.Get(),D3D12_QUERY_TYPE_TIMESTAMP,splitBase+index);
                };
                UINT nextStamp = 0;
                auto rasterStamp = [&](UINT index)
                {
                    if (queryHeap) while (nextStamp <= index)
                        cmd->EndQuery(queryHeap.Get(),D3D12_QUERY_TYPE_TIMESTAMP,slot*RasterTicks+nextStamp++);
                };
                if (sceneView && rasterView)
                {
                    rasterStamp(0);
                    if (hybridInfo.features & HybridInfo::Maps) DrawHybridMaps(cmd,scene,address,cb,hybridInfo);
                    rasterStamp(1);
                    DrawVisibility(cmd,scene,address,cameraRays && (frame->Flags & F::Profile));
                    if (frame->Fx.Debug >= 21u)
                        DrawFarHorizon(cmd,scene,address);
                    rasterStamp(2);
                }
                bind(cmd);

                const UINT gx = (width + 7) / 8;
                const UINT gy = (height + 7) / 8;

                if (sceneView)
                {
                    UavBarrier(cmd, nullptr);
                    InvalidateHistory();
                    if (rasterView)
                    {
                        // Overlap the grid, probes, sky LUT and fog with visibility,
                        // primary materials, camera clouds and billboard binning.
                        // Only runs asynchronously once cloudVolumeBuilt is true and skyCloudLutTex
                        // is already in UNORDERED_ACCESS from the end of the previous frame.
                        const bool refreshLut = (cb.giMode & RasterResetSky) || !(cb.frame & 3u);
                        const bool asyncCloudLut = (cb.giMode & RasterClouds) && refreshLut && raster.cloudVolumeBuilt && !raster.skyCloudLutSrv;
                        const bool needGrid = changes.gridState && !skipLightGridDispatch;
                        // CloudShadowAt samples the base volume in IntegrateFog. The
                        // initial UAV -> SRV transition stays on the synchronous path.
                        const bool buildVolume = (cb.giMode & RasterClouds) && !raster.cloudVolumeBuilt;
                        const bool probePass = cameraRays && (cb.flags & F::Probes);
                        const bool timeProbes = probePass && independent && census && queryHeap;
                        auto dispatchProbes = [&](ID3D12GraphicsCommandList* target)
                        {
                            UavBarrier(target,nextProbes.Get());
                            target->SetPipelineState(psoProbes.Get());
                            if (timeProbes)
                            {
                                // Only split on census frames. Each dispatch writes disjoint rows.
                                const UINT first=(RasterTicks+ComputeTicks+LampTicks)*FrameSlots+ProbeTicks*slot;
                                target->EndQuery(queryHeap.Get(),D3D12_QUERY_TYPE_TIMESTAMP,first);
                                for (UINT level=0;level<4;++level)
                                {
                                    target->SetComputeRoot32BitConstant(6,level,0);
                                    target->Dispatch(2,2,8);
                                    target->EndQuery(queryHeap.Get(),D3D12_QUERY_TYPE_TIMESTAMP,first+level+1);
                                }
                                target->ResolveQueryData(queryHeap.Get(),D3D12_QUERY_TYPE_TIMESTAMP,first,ProbeTicks,
                                    raster.readback.Get(),RasterReadbackStride*slot+ProbeReadback);
                            }
                            else target->Dispatch(2,2,independent ? 32 : 8);
                            UavBarrier(target,nextProbes.Get());
                        };
                        const bool wantAsyncRaster = !buildVolume && (probePass || (cb.flags & F::Fog) || asyncCloudLut || needGrid);
                        const bool overlapped = wantAsyncRaster && startAsync([&](ID3D12GraphicsCommandList* target)
                        {
                            if (needGrid)
                            {
                                UavBarrier(target, lightGrid.Get());
                                target->SetPipelineState(psoBuildGrid.Get());
                                target->Dispatch(4, 4, lightGridSlices);
                                UavBarrier(target, lightGrid.Get());
                            }
                            computeStamp(target,1);
                            if (probePass) dispatchProbes(target);
                            computeStamp(target,2);
                            if (asyncCloudLut)
                            {
                                target->SetPipelineState(raster.skyCloudLut.Get());
                                target->Dispatch(32, 16, 1);
                                UavBarrier(target, raster.skyCloudLutTex.Get());
                            }
                            computeStamp(target,3);
                        });
                        if (!overlapped) dispatchGrid();
                        cmd->SetPipelineState(raster.unpack.Get());
                        cmd->Dispatch(gx,gy,1);
                        TransitionLighting(cmd,raster.motion.Get(),true);
                        UavBarrier(cmd,nullptr);
                        rasterStamp(3);
                        if (cb.giMode & RasterClouds)
                        {
                            if (!raster.cloudVolumeBuilt)
                            {
                                cmd->SetPipelineState(raster.cloudVolume.Get());
                                cmd->Dispatch(16, 16, 16);
                                TransitionLighting(cmd, raster.cloudBaseVol.Get(), true);
                                TransitionLighting(cmd, raster.cloudDetailVol.Get(), true);
                                TransitionLighting(cmd, raster.skyTransmittanceLut.Get(), true);
                                raster.cloudVolumeBuilt = true;
                            }
                            if (refreshLut && (!overlapped || !asyncCloudLut))
                            {
                                if (raster.skyCloudLutSrv)
                                {
                                    TransitionLighting(cmd, raster.skyCloudLutTex.Get(), false);
                                    raster.skyCloudLutSrv = false;
                                }
                                cmd->SetPipelineState(raster.skyCloudLut.Get());
                                cmd->Dispatch(32, 16, 1);
                            }
                            // Camera clouds sample the immutable base/detail volumes
                            // and transmittance, independent of the reflection LUT.
                            if (refreshLut)
                            {
                                raster.cloudEpoch = cloudEpoch;
                                std::memcpy(raster.cloudEye,cb.eyePosition,sizeof(raster.cloudEye));
                            }
                            const UINT halfW = (width + 1u) / 2u, halfH = (height + 1u) / 2u;
                            cmd->SetPipelineState(raster.renderClouds.Get());
                            cmd->Dispatch((halfW + 7u) / 8u, (halfH + 7u) / 8u, 1);
                            UavBarrier(cmd, raster.cloudsHistory[cb.frame & 1u].Get());
                        }
                        rasterStamp(4);
                        if (cb.giMode & RasterParticleBins)
                        {
                            cmd->SetPipelineState(raster.binBillboards.Get());
                            cmd->Dispatch((width+63)/64,(height+63)/64,1);
                            UavBarrier(cmd,raster.billboardMasks.Get());
                        }
                        rasterStamp(5);
                        if (overlapped) joinAsync();
                        if (cb.giMode & RasterClouds)
                        {
                            TransitionLighting(cmd,raster.skyCloudLutTex.Get(),true);
                            raster.skyCloudLutSrv = true;
                        }
                        rasterStamp(6);
                        if (cb.flags & F::Fog)
                        {
                            if (!overlapped) integrate(cmd);
                            if (!overlapped || !asyncFog->split) TransitionLighting(cmd,froxels.Get(),true);
                        }
                        rasterStamp(7);
                        if (!overlapped && probePass) dispatchProbes(cmd);
                        rasterStamp(8);
                        if (cb.giMode & RasterNrd)
                        {
                            nrd.TransitionExternal(cmd, nrd.inPenumbra, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                            nrd.TransitionExternal(cmd, nrd.inDiffRadHit, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                        }
                        auto* queuedShade = hybrid ? raster.split.shade.Get() : raster.split.shadePt.Get();
                        if (splitMask&1u)
                        {
                            auto* args = raster.split.solarArgs.Get();
                            const UINT rows = batches == 1 ? gy : batchPixels/(width*8u);
                            for (UINT b=0; b<batches; ++b)
                            {
                                cmd->SetComputeRoot32BitConstant(6,b,0);
                                cmd->SetPipelineState(queuedShade);
                                cmd->Dispatch(gx,(std::min)(rows,gy-b*rows),1);
                                UavBarrier(cmd,nullptr);
                                BufferUse(cmd,args,D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,false);
                                splitStamp(0);
                                cmd->SetPipelineState(raster.split.solar.Get());
                                countThreads(0,true);
                                cmd->ExecuteIndirect(indirect.Get(),1,args,b*sizeof(D3D12_DISPATCH_ARGUMENTS),nullptr,0);
                                countThreads(0,false);
                                BufferUse(cmd,args,D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,true);
                                UavBarrier(cmd,nullptr);
                            }
                        }
                        else
                        {
                            cmd->SetPipelineState(raster.shade.Get());
                            cmd->Dispatch(gx,gy,1);
                        }
                        // Execute each producer/consumer pair before recycling
                        // its shared scratch. Both stages use local packet IDs
                        // and the same indirect argument offset.
                        auto dispatchHits = [&](UINT query, ID3D12Resource* args, UINT first, UINT stride,
                                                ID3D12PipelineState* trace, ID3D12PipelineState* shade)
                        {
                            for (UINT b=0; b<batches; ++b)
                            {
                                if (b) UavBarrier(cmd,nullptr);
                                cmd->SetComputeRoot32BitConstant(6,b,0);
                                const UINT64 offset = (first+b*stride)*sizeof(D3D12_DISPATCH_ARGUMENTS);
                                cmd->SetPipelineState(trace);
                                countThreads(query,true);
                                cmd->ExecuteIndirect(indirect.Get(),1,args,offset,nullptr,0);
                                countThreads(query,false);
                                UavBarrier(cmd,nullptr);
                                splitStamp(query);
                                cmd->SetPipelineState(shade);
                                cmd->ExecuteIndirect(indirect.Get(),1,args,offset,nullptr,0);
                            }
                        };
                        rasterStamp(9);
                        if (directHistory && (cameraSampling & Protocol::CameraSampling::MovingShadows))
                            UavBarrier(cmd,raster.directHistory[cb.frame & 1u].Get());
                        if (frame->Fx.Debug >= 21u)
                        {
                            UavBarrier(cmd,nativeOutput);
                            if (cb.giMode & RasterNrd) UavBarrier(cmd,raster.filterScratch.Get());
                            if (cb.giMode & RasterCompact)
                            {
                                cmd->SetPipelineState(raster.classifyBounce.Get());
                                cmd->Dispatch(gx,gy,1);
                                rasterStamp(10);
                                auto dispatchQueue = [&](UINT offset, ID3D12PipelineState* first, ID3D12PipelineState* second = nullptr)
                                {
                                    UavBarrier(cmd,nullptr);
                                    auto* args = raster.dispatchArgs[offset].Get();
                                    BufferUse(cmd,args,D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,false);
                                    if (offset==0u && (splitMask&8u))
                                    {
                                        auto& split=raster.split;
                                        dispatchHits(3,args,0,2,split.intersectDiffuse.Get(),split.shadeDiffuse.Get());
                                        UavBarrier(cmd,nullptr);
                                        rasterStamp(11);
                                        dispatchHits(4,args,1,2,split.intersectGlossy.Get(),split.shadeGlossy.Get());
                                        BufferUse(cmd,args,D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,true);
                                        return;
                                    }
                                    if (offset==1u && (splitMask&2u))
                                    {
                                        dispatchHits(1,args,0,1,raster.split.intersectSecond.Get(),raster.split.shadeSecond.Get());
                                        BufferUse(cmd,args,D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,true);
                                        return;
                                    }
                                    cmd->SetPipelineState(first);
                                    cmd->ExecuteIndirect(indirect.Get(),1,args,0,nullptr,0);
                                    if (second)
                                    {
                                        rasterStamp(11);
                                        cmd->SetPipelineState(second);
                                        cmd->ExecuteIndirect(indirect.Get(),1,args,12,nullptr,0);
                                    }
                                    BufferUse(cmd,args,D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,true);
                                };
                                const auto& variant = raster.diffuse[raster.fastDiffuse];
                                if (cb.giMode & RasterWavefront)
                                {
                                    dispatchQueue(0,variant.wave.Get(),raster.waveGlossy.Get());
                                    rasterStamp(12);
                                    // Preserve the timestamp slots even for disabled queues.
                                    if (policy.depth != 1u) dispatchQueue(1,raster.waveSecond.Get());
                                    rasterStamp(13);
                                    if (!policy.depth || policy.depth == 3u) dispatchQueue(2,raster.waveThird.Get());
                                }
                                else dispatchQueue(0,variant.first.Get(),raster.glossyBounce.Get());
                            }
                            else
                            {
                                rasterStamp(10);
                                cmd->SetPipelineState(raster.bounce.Get());
                                cmd->Dispatch((width+15)/16,(height+7)/8,1);
                            }
                        }
                        rasterStamp(12);
                        rasterStamp(14);
                        if (overlapped && asyncFog->split)
                        {
                            // Reflected segments read the previous fog history. Only
                            // the final layers need this frame's integrated volume.
                            Check(cmd->Close(), "DXR lighting before fog resolve");
                            cmd = asyncFog->tail.Get();
                            bind(cmd);
                            TransitionLighting(cmd,froxels.Get(),true);
                        }
                        if (frame->Fx.Debug >= 21u && cb.waterFlags)
                        {
                            // The direct, compact and continuation passes append to one
                            // queue. Water reads the completed signal before accumulation.
                            UavBarrier(cmd,nullptr);
                            cmd->SetPipelineState(raster.shadeWater.Get());
                            if (indirect)
                            {
                                auto* args = raster.waterArgs.Get();
                                BufferUse(cmd,args,D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,false);
                                cmd->ExecuteIndirect(indirect.Get(),1,args,0,nullptr,0);
                                BufferUse(cmd,args,D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,true);
                            }
                            else
                            {
                                // Match DispatchSize in dxrpathqueue.hlsli. Excess lanes
                                // exit on the GPU counter without reading a job.
                                const UINT groups = (width*height+63u)/64u;
                                cmd->Dispatch((std::min)(groups,DispatchRow),(groups+DispatchRow-1u)/DispatchRow,1);
                            }
                            UavBarrier(cmd,nativeOutput ? nativeOutput : litComposite.Get());
                        }
                        rasterStamp(15);
                        if (frame->Fx.Debug >= 21u)
                        {
                            UavBarrier(cmd,raster.history[cb.frame & 1u].Get());
                            if (cb.giMode & RasterCompact) UavBarrier(cmd,raster.specHistory[cb.frame & 1u].Get());
                            if (cb.giMode & RasterCompact) UavBarrier(cmd,raster.moments[cb.frame & 1u].Get());
                            if (cb.giMode & RasterNrd)
                                nrd.TransitionExternal(cmd,nrd.inMv,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                            if (hybridInfo.features & HybridInfo::Film) UavBarrier(cmd,raster.waterJobs.Get());
                            cmd->SetPipelineState(raster.accumulate.Get());
                            cmd->Dispatch(gx,gy,1);
                        }
                        if (frame->Fx.Debug >= 21u)
                            UavBarrier(cmd,raster.moments[cb.frame & 1u].Get());
                        rasterStamp(16);
                        if (cb.giMode & RasterSpatial)
                        {
                            if (cb.giMode & RasterNrd)
                            {
                                UavBarrier(cmd,nativeOutput);
                                UavBarrier(cmd,raster.history[cb.frame & 1u].Get());
                                UavBarrier(cmd,raster.specHistory[cb.frame & 1u].Get());
                                UavBarrier(cmd,raster.filterScratch.Get());
                                UavBarrier(cmd,nrd.inMv.resource.Get());
                                nrd.TransitionExternal(cmd, nrd.inNormalRoughness, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                                nrd.TransitionExternal(cmd, nrd.inViewZ, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                                UavBarrier(cmd,nrd.inDiffRadHit.resource.Get());
                                nrd.TransitionExternal(cmd, nrd.inSpecRadHit, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                                cmd->SetPipelineState(raster.prepareNrd.Get());
                                cmd->Dispatch(gx,gy,1);
                                UavBarrier(cmd,nativeOutput);
                                const bool denoised = nrd.Denoise(cmd, cb.worldToClip, cb.clipToRelativeWorld, cb.eyePosition,
                                    cb.sunDirection, cb.jitter, cb.previousJitter, width, height, cb.frame, slot,
                                    !(cb.giMode & RasterHistoryValid), cb.maxRayDistance, (policy.study & StudyResponsive)!=0);
                                ID3D12DescriptorHeap* mainHeaps[] = { srvUavHeap.Get() };
                                cmd->SetDescriptorHeaps(1, mainHeaps);
                                bind(cmd);
                                if (!denoised)
                                {
                                    log("NRD dispatch validation failed, resolving raw lighting and switching to SVGF");
                                    raster.nrdPipeFailed = true;
                                    UavBarrier(cmd,nrd.inPenumbra.resource.Get());
                                    UavBarrier(cmd,nrd.inDiffRadHit.resource.Get());
                                    UavBarrier(cmd,nrd.inSpecRadHit.resource.Get());
                                }
                                if (channel == CameraSunDiffuse || channel == CameraSunSpecular)
                                    UavBarrier(cmd,raster.diagnostic.Get());
                                cmd->SetPipelineState(denoised ? raster.resolveNrd.Get() : raster.resolveRawNrd.Get());
                                cmd->Dispatch(gx,gy,1);
                            }
                            else
                            {
                                UavBarrier(cmd,nativeOutput);
                                UavBarrier(cmd,raster.history[cb.frame & 1u].Get());
                                if (cb.giMode & RasterCompact) UavBarrier(cmd,raster.specHistory[cb.frame & 1u].Get());
                                cmd->SetPipelineState(raster.filter.Get());
                                cmd->Dispatch(gx,gy,1);
                                if (cb.giMode & RasterWideFilter)
                                {
                                    UavBarrier(cmd,raster.history[(cb.frame ^ 1u) & 1u].Get());
                                    cmd->SetPipelineState(raster.filterWide.Get());
                                    cmd->Dispatch(gx,gy,1);
                                    if (cb.giMode & RasterFinalFilter)
                                    {
                                        UavBarrier(cmd,raster.filterScratch.Get());
                                        cmd->SetPipelineState(raster.filterFinal.Get());
                                        cmd->Dispatch(gx,gy,1);
                                    }
                                }
                            }
                        }
                        rasterStamp(17);
                        // Bounce filtering has finished reading motion. Composition
                        // writes the virtual primary guides for the final consumer.
                        TransitionLighting(cmd,raster.motion.Get(),false);
                        if (frame->Fx.Debug >= 21u)
                        {
                            UavBarrier(cmd,nativeOutput);
                            if (cameraRays)
                            {
                                if (layerHistory && (cameraSampling & Protocol::CameraSampling::MirrorLayer))
                                    UavBarrier(cmd,layerHistory.Get());
                                if (hybridInfo.features & HybridInfo::Film)
                                {
                                    UavBarrier(cmd,nullptr);
                                    auto* args = raster.waterArgs.Get();
                                    BufferUse(cmd,args,D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,false);
                                    if (splitMask&4u)
                                        dispatchHits(2,args,1,2,raster.split.intersectFilm.Get(),raster.split.shadeFilm.Get());
                                    else
                                    {
                                        cmd->SetPipelineState(raster.film.Get());
                                        cmd->ExecuteIndirect(indirect.Get(),1,args,sizeof(D3D12_DISPATCH_ARGUMENTS),nullptr,0);
                                    }
                                    BufferUse(cmd,args,D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,true);
                                }
                                else
                                {
                                    cmd->SetPipelineState(raster.film.Get());
                                    cmd->Dispatch(gx,gy,1);
                                }
                                UavBarrier(cmd,nativeOutput);
                            }
                            rasterStamp(18);
                            if (hasMedia || hasMirrors)
                            {
                                // Retire the last surface readers before reusing the owner
                                // word. Publish optical colour, distance and layer history
                                // together before tracing foreground sheets.
                                UavBarrier(cmd,nullptr);
                                cmd->SetPipelineState(raster.optics.Get());
                                cmd->Dispatch(gx,gy,1);
                                UavBarrier(cmd,nullptr);
                            }
                            else if (layerHistory) UavBarrier(cmd,layerHistory.Get());
                            // Nested inside final_post. Both boundaries are on the
                            // direct queue even when the hit lists span batches.
                            if (queryHeap && census)
                                cmd->EndQuery(queryHeap.Get(),D3D12_QUERY_TYPE_TIMESTAMP,finalBase);
                            cmd->SetPipelineState(raster.composite.Get());
                            cmd->Dispatch(gx,gy,1);
                            if (queryHeap && census)
                                cmd->EndQuery(queryHeap.Get(),D3D12_QUERY_TYPE_TIMESTAMP,finalBase+1u);
                        }
                        if (cb.flags & F::Fog) TransitionLighting(cmd,froxels.Get(),false);
                        if ((cb.giMode & RasterClouds) && raster.skyCloudLutSrv)
                        {
                            TransitionLighting(cmd,raster.skyCloudLutTex.Get(),false);
                            raster.skyCloudLutSrv = false;
                        }
                        if (cb.giMode & RasterPostFx)
                        {
                            // Finish history reads and the last use of filterScratch.
                            TransitionLighting(cmd,raster.motion.Get(),true);
                            UavBarrier(cmd,nullptr);
                            cmd->SetPipelineState(raster.postFxExtract.Get());
                            cmd->Dispatch(gx,gy,1);
                            // Finish HDR reads as well as bloom and snapshot writes.
                            UavBarrier(cmd,nullptr);
                            cmd->SetPipelineState(raster.postFxCombine.Get());
                            cmd->Dispatch(gx,gy,1);
                            TransitionLighting(cmd,raster.motion.Get(),false);
                        }
                        rasterStamp(19);
                        rememberGrid();
                        // The legacy reflection allowance can be as low as 3 ms.
                        // A full camera pass needs a whole-frame target.
                        const float pathTarget = cameraRays ? cameraTarget :
                            frame->Fx.Debug == 22u ? (std::max)(requested,16.f) : requested;
                        const auto& maps=raster.shadows.lamps;
                        raster.samples[slot] = {width,height,scene.RasterDisabled(),disabled,frame->FrameIndex,frame->SceneEpoch,pathTarget,cameraRays,cb.giMode,
                            overlapped && measureCompute ? asyncFog->ticksPerMs : 0.0,cb.environment[3] > 0.f,
                            hybridInfo.features,cameraSampling,maps.mapped,UINT(std::popcount(hybridInfo.refresh)),
                            census,(frame->Flags & F::Profile) != 0,cb.lightCount,scene.PlacedInstances(),raster.billboardCount,
                            maps.tiers[0],maps.tiers[1],maps.tiers[2],maps.overlays,UINT(std::popcount(maps.jobs[0].faces)),
                            UINT(std::popcount(maps.jobs[1].faces)),maps.fallbackFaces,raster.shadows.sun.mask,{},
                            timeProbes ? (overlapped ? asyncFog->ticksPerMs : double(timestampFreq)/1000.) : 0.,
                            splitMask,raster.shadows.sun.dormant,raster.shadows.sun.changedKeys,
                            raster.shadows.sun.rebuilt,raster.shadows.sun.deferred,
                            raster.shadows.sun.late,raster.shadows.sun.rotated,filmSlots,measureThreads,batches,
                            raster.worldBytes,samplingDomains,policy};
                        if (measureThreads)
                            for (UINT j=0;j<SplitTicks;++j) if (splitMask&(1u<<j))
                                cmd->ResolveQueryData(invocationHeap.Get(),D3D12_QUERY_TYPE_PIPELINE_STATISTICS,
                                    slot*SplitTicks+j,1,raster.readback.Get(),RasterReadbackStride*slot+
                                    InvocationReadback+sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS)*j);
                        if (queryHeap && census)
                            cmd->ResolveQueryData(queryHeap.Get(),D3D12_QUERY_TYPE_TIMESTAMP,finalBase,FinalTicks,
                                raster.readback.Get(),RasterReadbackStride*slot+FinalReadback);
                        if (batches == 1 && queryHeap && census)
                            for (UINT j=0;j<SplitTicks;++j) if (splitMask&(1u<<j))
                                cmd->ResolveQueryData(queryHeap.Get(),D3D12_QUERY_TYPE_TIMESTAMP,splitBase+j,1,
                                    raster.readback.Get(),RasterReadbackStride*slot+SplitReadback+8u*j);
                        for (UINT j=0;j<SunCache::Count;++j)
                            raster.samples[slot].sunPixels[j]=raster.shadows.sun.updates[j].pixels;
                        if (queryHeap)
                            cmd->ResolveQueryData(queryHeap.Get(),D3D12_QUERY_TYPE_TIMESTAMP,slot*RasterTicks,
                                RasterTicks,raster.readback.Get(),RasterReadbackStride*slot+64u);
                        BufferUse(cmd,raster.args.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,false);
                        cmd->CopyBufferRegion(raster.readback.Get(),RasterReadbackStride*slot,raster.args.Get(),0,64);
                        const UINT countsOffset = RasterReadbackStride*slot+RasterCountsOffset;
                        if (cb.giMode & RasterWavefront)
                        {
                            cmd->CopyBufferRegion(raster.readback.Get(),countsOffset,raster.args.Get(),29*4,4);
                            cmd->CopyBufferRegion(raster.readback.Get(),countsOffset+4,raster.args.Get(),33*4,4);
                        }
                        if (cameraRays)
                        {
                            cmd->CopyBufferRegion(raster.readback.Get(),RasterReadbackStride*slot+FrameCounterReadback,
                                raster.args.Get(),FrameCounterOffset,FrameCounterBytes);
                            cmd->CopyBufferRegion(raster.readback.Get(),countsOffset+8,raster.args.Get(),34*4,8);
                            cmd->CopyBufferRegion(raster.readback.Get(),countsOffset+16,raster.args.Get(),37*4,16);
                        }
                        if (cameraRays && scene.DetailEnabled())
                            cmd->CopyBufferRegion(raster.readback.Get(),RasterReadbackStride*slot+FeedbackReadback,
                                raster.args.Get(),FeedbackOffset+4,FeedbackSize);
                        BufferUse(cmd,raster.args.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,true);
                        if (cb.giMode & RasterGiMask)
                        {
                            raster.guide.Swap(raster.oldGuide);
                            giReservoirs.Swap(oldGiReservoirs);
                        }
                        raster.pending[slot] = true;
                        raster.lastFrame = cb.frame;
                        probeReady = cameraRays && (cb.flags & F::Probes);
                        if (probeReady) probes.Swap(nextProbes);
                        raster.lastQuality = cb.qualityFlags;
                        raster.lastPerf = disabled;
                        raster.lastMode = frame->Fx.Debug;
                        raster.lastCameraTarget = cameraTarget;
                        raster.lastSampling = cameraSampling;
                        raster.lastDomains = samplingDomains;
                        raster.lastPathPolicy = policy;
                        raster.lastGiMode = cb.giMode;
                        raster.lastDisabled = scene.RasterDisabled();
                        raster.lastWidth = width;
                        raster.lastHeight = height;
                    }
                    else
                    {
                        cmd->SetPipelineState(psoScene.Get());
                        cmd->Dispatch(gx, gy, 1);
                    }
                    litColor = nativeOutput ? nativeOutput : litComposite.Get();
                    if (!nativeOutput) TransitionLighting(cmd, litColor, true);
                    lastGi = false;
                    lastWater = 0;
                    sceneEpoch = frame->SceneEpoch;
                    finishFog();
                    drawnView = frame->Fx.Debug;
                    return glass != nullptr;
                }

                const UINT qBase = slot * RasterTicks;
                if (queryHeap)
                    cmd->EndQuery(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qBase + 0);

                dispatchGrid();
                rememberGrid();
                if (tiled || profile || tiledWater || detectWater)
                {
                    UavBarrier(cmd, tiledWater ? nullptr : workList.Get());
                    cmd->SetPipelineState(resetTiles.Get());
                    cmd->Dispatch(1, 1, 1);
                    UavBarrier(cmd, workList.Get());
                }
                if (tiledWater || detectWater)
                {
                    cmd->SetPipelineState(classifyWater.Get());
                    cmd->Dispatch((width + 15) / 16, (height + 15) / 16, 1);
                }
                if (tiled)
                {
                    cmd->SetPipelineState(classify.Get());
                    cmd->Dispatch(gx, gy, 1);
                }
                if (tiled || tiledWater)
                {
                    UavBarrier(cmd, nullptr);
                    cmd->SetPipelineState(tileArgs.Get());
                    cmd->Dispatch(1, 1, 1);
                    BufferUse(cmd, dispatchArgs.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, false);
                }
                auto dispatch = [&](ID3D12PipelineState* pipeline, ID3D12Resource* barrier = nullptr)
                {
                    if (!reflections) return;
                    cmd->SetPipelineState(pipeline);
                    if (tiled) cmd->ExecuteIndirect(indirect.Get(), 1, dispatchArgs.Get(), 0, nullptr, 0);
                    else cmd->Dispatch(gx, gy, 1);
                    UavBarrier(cmd, barrier);
                };
                // Without reflection dispatches retain ordering against the preceding frame.
                if (!reflections) UavBarrier(cmd, nullptr);
                bool sorted = false;
                if (reflections && !directTrace && !compactTrace && !sortedFailed && !(disabled & Protocol::PerfDisable::Sort))
                {
                    try { sorted = Pipeline(psoSorted, log, "TraceSorted", DxrTraceSortedShader); }
                    catch (const std::exception& ex)
                    {
                        sortedFailed = true;
                        log("DXR keeping original lane order: %s", ex.what());
                    }
                }
                dispatch(sorted ? psoSorted.Get() : psoTrace.Get());
                if (queryHeap)
                    cmd->EndQuery(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qBase + 1);

                dispatch(psoFill.Get());
                if (queryHeap)
                    cmd->EndQuery(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qBase + 2);

                dispatch(psoTemporal.Get());
                if (queryHeap)
                    cmd->EndQuery(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qBase + 3);

                dispatch(psoFilter.Get(), output);
                if (tiled && !tiledWater) BufferUse(cmd, dispatchArgs.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, true);
                if (queryHeap)
                    cmd->EndQuery(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qBase + 4);

                if (traceGlass)
                {
                    cmd->SetPipelineState(psoGlass.Get());
                    cmd->Dispatch(((std::max)(width / 2, 1u) + 7) / 8, ((std::max)(height / 2, 1u) + 7) / 8, 1);
                    UavBarrier(cmd, nullptr);
                }
                if (queryHeap)
                    cmd->EndQuery(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qBase + 5);
                if (lighting)
                {
                    if (reflections && !traceGlass) UavBarrier(cmd, nullptr);
                    auto updateProbes = [&](ID3D12GraphicsCommandList* target)
                    {
                        if (!(cb.flags & F::Probes)) return;
                        UavBarrier(target, nextProbes.Get());
                        target->SetPipelineState(psoProbes.Get());
                        target->Dispatch(2, 2, 8);
                        UavBarrier(target, nextProbes.Get());
                    };
                    // Both dispatches read the last completed probe atlas.
                    const bool overlap = (cb.flags & (F::Fog | F::Probes)) && startAsync(updateProbes);
                    if (!overlap) updateProbes(cmd);
                    if (queryHeap)
                        cmd->EndQuery(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qBase + 6);
                    if (!overlap) integrate(cmd);
                    if (queryHeap)
                        cmd->EndQuery(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qBase + 7);
                    if (deferred)
                    {
                        cmd->SetPipelineState(psoDiffuseHits.Get());
                        cmd->Dispatch((width + 31) / 32, (height + 15) / 16, 1);
                        UavBarrier(cmd, giReservoirs.Get());
                        if (!(cb.qualityFlags & 33554432u)) UavBarrier(cmd, receivers.Get());
                    }
                    if (queryHeap)
                        cmd->EndQuery(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qBase + 8);
                    if (surfaceLighting)
                    {
                        blockersValid = changes.blockerCount != 0;
                        cmd->SetPipelineState(deferred ? psoShadeLighting.Get() : psoLighting.Get());
                        cmd->Dispatch((width + 15) / 16, (height + 15) / 16, 1);
                        UavBarrier(cmd, nullptr);
                    }
                    if (queryHeap)
                        cmd->EndQuery(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qBase + 9);
                    if (traceWater)
                    {
                        cmd->SetPipelineState(psoWater.Get());
                        if (tiledWater)
                        {
                            cmd->ExecuteIndirect(indirect.Get(), 1, dispatchArgs.Get(), sizeof(D3D12_DISPATCH_ARGUMENTS), nullptr, 0);
                            BufferUse(cmd, dispatchArgs.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, true);
                        }
                        else cmd->Dispatch((width + 15) / 16, (height + 15) / 16, 1);
                        UavBarrier(cmd, nullptr);
                    }
                    if (queryHeap)
                        cmd->EndQuery(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qBase + 10);
                    if (overlap) joinAsync();
                    // The direct queue joins async integration before this transition.
                    if (cb.flags & F::Fog) TransitionLighting(cmd, froxels.Get(), true);
                    if (layers && layerHistory) UavBarrier(cmd,layerHistory.Get());
                    cmd->SetPipelineState(psoResolve.Get());
                    cmd->Dispatch(gx, gy, 1);
                    if (cb.flags & F::Fog) TransitionLighting(cmd, froxels.Get(), false);
                    if (surfaceLighting && previousLighting)
                    {
                        if (fastLighting) fastLighting.Swap(oldFastLighting);
                        // GI resolve writes the cleaned centre directly to u13
                        // after the TraceLighting UAV barrier. Other modes keep
                        // the original ping-pong without a resolve write.
                        if (!(cb.flags & (F::DiffuseGI | F::Emissive)))
                            lightingDelta.Swap(previousLighting);
                        lightingSurface.Swap(previousSurface);
                        if (useReservoirs) reservoirs.Swap(previousReservoirs);
                        if (cb.giMode) giReservoirs.Swap(oldGiReservoirs);
                    }
                    if (traceWater)
                    {
                        waterDelta.Swap(previousWater);
                        waterNormals.Swap(previousWaterNormals);
                    }
                    litColor = nativeOutput ? nativeOutput : litComposite.Get();
                    if (!nativeOutput) TransitionLighting(cmd, litColor, true);
                }
                if (queryHeap)
                {
                    if (lighting)
                        cmd->EndQuery(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qBase + 11);
                    cmd->ResolveQueryData(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qBase, lighting ? TimestampsPerFrame : 6,
                        queryReadback.Get(), uint64_t(qBase) * sizeof(uint64_t));
                    targetAtSubmit[slot] = target;
                    widthAtSubmit[slot] = width;
                    heightAtSubmit[slot] = height;
                    timingWritten[slot] = true;
                    timingGlass[slot] = traceGlass;
                    timingLighting[slot] = lighting;
                }

                if (profile || detectWater)
                {
                    BufferUse(cmd, workList.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, false);
                    lensReady[slot] = captureLenses;
                    if (captureLenses)
                    {
                        lensFrames[slot] = cb.frame;
                        lensRows[slot] = previousLenses;
                    }
                    cmd->CopyBufferRegion(counters.Get(), slot * ReadbackBytes, workList.Get(), 0,
                        captureLenses ? ReadbackBytes : EventBytes);
                    BufferUse(cmd, workList.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, true);
                    counterReady[slot] = profile;
                    waterProbeReady[slot] = detectWater;
                }
                const UINT paths = (sorted ? 1u : 0u) | (changes.gridState ? 2u : 0u) |
                    (asyncFog && asyncFog->pending ? ((cb.flags & F::Fog ? 4u : 0u) |
                        (cb.flags & F::Probes ? 8u : 0u)) : 0u);
                if (paths != lastPaths)
                {
                    lastPaths = paths;
                    log("DXR active paths: sorted hits %u, shared light grid %u, async fog %u, async probes %u",
                        paths & 1u, (paths >> 1u) & 1u, (paths >> 2u) & 1u, paths >> 3u);
                }
                probeReady = lighting && (cb.flags & F::Probes);
                if (probeReady) probes.Swap(nextProbes);
                finishFog();
                previousGlass = traceGlass;
                wroteMotion = reflections;
                parity ^= 1u;
                hasHistory = true;
                lastGi = cb.giMode != 0;
                lastWater = cb.waterFlags;
                std::memcpy(waterForward, cb.worldToClip[3], sizeof(waterForward));
                lastSampling = sampling;
                lastLightingEpoch = cb.cacheEpoch;
                haveCellKeys = trackCells;
                lastQualityFlags = cb.qualityFlags;
                lastFrame = frame->FrameIndex;
                sceneEpoch = frame->SceneEpoch;
                if (lighting && surfaceLighting && (cb.flags & F::LocalShadows))
                    scene.ConfirmLocalShadows();
                return glass != nullptr;
            }
            catch (const std::exception& ex)
            {
                failed = true;
                log("DXR reflections disabled: %s", ex.what());
                return false;
            }
        }

    private:
        static constexpr uint32_t ReuseGlass = 1u << 23; // helper-only, matching FlagReuseGlass
        static constexpr UINT RadianceWidth = 2048;
        static constexpr UINT RadianceHeight = 1280; // final 256 rows hold surface samples
        static constexpr UINT SrvCount = 35;
        static constexpr UINT UavBase = SrvCount;
        static constexpr UINT UavCount = 77;
        DxrNrd::Denoiser<FrameSlots> nrd;
        static constexpr UINT BindlessBase = UavBase + UavCount;
        static constexpr UINT BindlessCount = Protocol::MaxBindlessTextures;
        static constexpr UINT RadianceCacheSlot = UavBase + 6;
        static constexpr UINT DescriptorCount = SrvCount + UavCount + BindlessCount;
        uint32_t uploadedBindlessVersion[FrameSlots]{};
        uint32_t uploadedBindlessSlots[FrameSlots][Protocol::MaxBindlessTextures]{};
        bool bindlessInitialized[FrameSlots]{};
        static constexpr UINT TimestampsPerFrame = 12, RasterTicks = 20, ComputeTicks = 5, LampTicks = 4+4*SunCache::Count, ProbeTicks = 5, SplitTicks = 5;
        static constexpr UINT FinalTicks = 2;
        RasterTimings lastTimings{};
        static_assert(RasterTicks == 1 + RasterTimings::Count);
        static constexpr UINT64 NeeOffset = (sizeof(Constants) + 255) & ~UINT64(255);
        static constexpr UINT64 RippleOffset = NeeOffset + sizeof(NeeCache::Data);
        static constexpr UINT64 OptionsOffset = RippleOffset + sizeof(Ripples::Data);
        static_assert(OptionsOffset - NeeOffset == 21248); // NeeGuides up to passOptions
        static constexpr UINT64 TreeOffset = OptionsOffset + 16;
        static constexpr UINT64 DetailsOffset = TreeOffset + sizeof(LightTree);
        static constexpr UINT64 SceneExtrasOffset = DetailsOffset + sizeof(Ripples::Details);
        static_assert(SceneExtrasOffset + sizeof(SceneExtras) - NeeOffset == 28640);
        static constexpr UINT64 WaterOffset = SceneExtrasOffset + sizeof(SceneExtras);
        static constexpr UINT64 NearWaterOffset = WaterOffset + sizeof(Protocol::WaterGrid);
        static constexpr UINT64 GeometryOffset = NearWaterOffset + sizeof(Protocol::WaterGrid);
        static constexpr UINT64 MaterialsOffset = GeometryOffset + 1024;
        static_assert(MaterialsOffset - NeeOffset == 38016);
        static_assert(Protocol::MaxEmissionBands == 16 && Protocol::MaxNormalLayouts == 4);
        static constexpr UINT64 SpriteGroupsOffset = MaterialsOffset + sizeof(Protocol::MaterialInputs);
        static constexpr UINT64 ReflectorOffset = SpriteGroupsOffset + sizeof(SpriteGroups);
        using ReflectorTiles = std::array<uint32_t,72>; // 64 x 36 bits
        static constexpr UINT64 HeightFogOffset = ReflectorOffset + sizeof(ReflectorTiles);
        static_assert(HeightFogOffset - NeeOffset == 39200);
        static constexpr UINT64 SecondaryDistantOffset = HeightFogOffset + sizeof(Protocol::FrameData::HeightFog);
        static constexpr UINT64 HybridOffset = SecondaryDistantOffset + sizeof(Protocol::FrameData::SecondaryDistant);
        static_assert(HybridOffset - NeeOffset == 39232);
        static constexpr UINT64 IrradianceOffset = HybridOffset + 16;
        static constexpr UINT64 HeightOffset = IrradianceOffset + sizeof(Protocol::IrradianceGrid);
        static constexpr UINT64 GuideHeightOffset = HeightOffset + sizeof(HeightMasks);
        static constexpr UINT64 ProposalOffset = GuideHeightOffset + 4096;
        static constexpr UINT64 SunOffset = ProposalOffset + sizeof(LightProposal);
        static constexpr UINT64 SunBytes = SunCache::Count*sizeof(SunProjection);
        static_assert(SunOffset - NeeOffset == 63088);
        static constexpr UINT64 SplitOffset = SunOffset + SunBytes;
        static constexpr UINT64 SobolOffset = SplitOffset + 16;
        static constexpr UINT64 BlueOffset = SobolOffset + sizeof(CameraPoint);
        static_assert(BlueOffset-NeeOffset == 63488);
        static_assert(BlueOffset+NoiseSliceBytes-NeeOffset == 65536);
        static_assert(sizeof(DxrCameraNoise)==64u*NoiseSliceBytes);
        static constexpr UINT64 EffectsOffset = (BlueOffset + NoiseSliceBytes + 255) & ~UINT64(255);
        static_assert(SpriteGroupsOffset - NeeOffset == 38720);
        static_assert(ReflectorOffset - NeeOffset == 38912);

        static void ProjectReflectors(const DxrScene::Scene& scene, const Protocol::FrameData& frame, ReflectorTiles& tiles)
        {
            for (const auto& group : scene.Reflectors())
            for (const auto& inst : group)
            {
                float facing = 0.f;
                for (int k=0; k<3; ++k)
                    facing += (frame.EyePosition[k]-inst.Transform[k][3])*inst.Transform[k][2];
                if (!(facing > 0.f)) continue;
                float x0=64, x1=-1, y0=36, y1=-1;
                struct Clip { float x, y, w; } corners[4];
                for (int i=0; i<4; ++i)
                {
                    float p[3];
                    for (int k=0; k<3; ++k)
                    {
                        const auto& m = inst.Transform[k];
                        p[k] = (m[3]-frame.EyePosition[k]) + ((i&1) ? m[0] : -m[0]) + ((i&2) ? m[1] : -m[1]);
                    }
                    const auto project = [&](int row) {
                        // Project relative directions as in RelativeWorldAt.
                        const auto& r = frame.WorldToClip[row];
                        return r[0]*p[0]+r[1]*p[1]+r[2]*p[2];
                    };
                    corners[i] = {project(0),project(1),project(3)};
                }
                // Clip edges before division. A side mirror passing behind
                // the eye should not enable queries across the whole screen.
                const auto include = [&](Clip p) {
                    const float x = 32.f*(1.f+p.x/p.w);
                    const float y = 18.f*(1.f-p.y/p.w);
                    x0=std::min(x0,x); x1=std::max(x1,x);
                    y0=std::min(y0,y); y1=std::max(y1,y);
                };
                constexpr float front = 0.001f;
                for (int i=0; i<4; ++i)
                {
                    const auto a = corners[i];
                    if (!(a.w >= front)) continue;
                    include(a);
                    for (int axis : {1,2})
                    {
                        const auto b = corners[i^axis];
                        if (!(b.w < front)) continue;
                        const float t = (a.w-front)/(a.w-b.w);
                        include({a.x+t*(b.x-a.x),a.y+t*(b.y-a.y),front});
                    }
                }
                if (x1 < x0 || y1 < y0) continue;
                for (int y=int(std::max(0.f,y0-0.1f)); y<=int(std::min(35.f,y1+0.1f)); ++y)
                    for (int x=int(std::max(0.f,x0-0.1f)); x<=int(std::min(63.f,x1+0.1f)); ++x)
                        tiles[2*y+x/32] |= 1u << (x&31);
            }
        }
        // Each light-grid cell indexes up to 96 live LED runs in b2.
        using TickerCells = uint32_t[256][4];
        static_assert(Protocol::MaxTickerRuns == 96);
        static constexpr UINT64 TickerOffset = EffectsOffset + sizeof(Protocol::Effects) + sizeof(Ripples::Surface);
        using TrafficHeights = float[32][32];
        static constexpr UINT64 TrafficOffset = TickerOffset + sizeof(TickerCells);
        static constexpr UINT64 HistoryOffset = TrafficOffset + sizeof(TrafficHeights);
        struct EmissionHistory
        {
            DxrScene::EmissionMap lenses;
            uint32_t lamps[64];
            uint32_t signs[16];
            uint32_t night, blockerCount, reuseBlockers, gridState;
        };
        static_assert(Protocol::MaxEmissiveDraws == 512);
        static constexpr UINT64 VisibilityOffset = (HistoryOffset + sizeof(EmissionHistory) + 15) & ~UINT64(15);
        static_assert(VisibilityOffset - EffectsOffset == 62816);
        // Shared by both queues. The ninth height mask covers samples outside the slab.
        struct FogGuides
        {
            uint32_t height[9][8], words[64];
            uint32_t instances, enabled, anyLamp, cache;
            float previousEye[3], previousSlices;
            Protocol::FogCloudTile cloud;
        };
        static_assert(sizeof(FogGuides) == 656);
        static constexpr UINT64 FogOffset = VisibilityOffset + sizeof(DxrScene::Scene::VisibilityGrid);
        static constexpr UINT64 ConstantStride = (FogOffset + sizeof(FogGuides) + 255) & ~UINT64(255);
        static_assert(ConstantStride - EffectsOffset <= 65536);
        static_assert(EffectsOffset - NeeOffset <= 65536);
        static_assert(ConstantStride % 256 == 0);

        PipelineCompiler compiler;
        uint64_t adapterKey = 0, rootHash = 0;
        bool pipelinesPending = false;
        bool directTrace = false, compactTrace = false, coreReady = false, clearedReflection = false;
        D3D12_PIPELINE_STATE_FLAGS pipelineFlags = D3D12_PIPELINE_STATE_FLAG_NONE;
        ID3D12Device5* device = nullptr;
        ComPtr<ID3D12RootSignature> rootSig;
        ComPtr<ID3D12PipelineState> resetTiles, classify, tileArgs;
        ComPtr<ID3D12CommandSignature> indirect;
        ComPtr<ID3D12Resource> workList, dispatchArgs, counters;
        bool counterReady[FrameSlots]{};
        LightHistory lightHistory;
        NeeCache nee;
        uint64_t uploadedNeeVersion[FrameSlots]{};
        Ripples ripples;
        static constexpr UINT WaterCount = 52;
        static constexpr UINT EventCount = 64; // workList header, matches ResetTiles
        static constexpr UINT EventBytes = sizeof(uint32_t) * EventCount;
        static constexpr UINT LensWords = 19;
        static constexpr UINT HeaderWords = EventCount + 64 * LensWords;
        static constexpr UINT ReadbackBytes = HeaderWords * sizeof(uint32_t);
        bool lensReady[FrameSlots]{};
        uint32_t lensFrames[FrameSlots]{};
        uint64_t events[EventCount]{};
        uint32_t profiles = 0, lastDisabled = ~0u;
        double gpuMs[300]{}, budgetSum = 0;
        unsigned budgetSamples = 0;
        float pressure = 0, target = 0;
        bool lastPressure = false;
        ComPtr<ID3D12PipelineState> psoTrace, psoFill, psoTemporal, psoFilter, psoGlass, psoLighting, psoResolve, psoScene;
        ComPtr<ID3D12PipelineState> psoDiffuseHits, psoShadeLighting;
        ComPtr<ID3D12PipelineState> psoSorted;
        bool sortedFailed = false, gridFailed = false;
        UINT lastPaths = ~0u;
        bool deferredFailed = false;
        bool sceneViewFailed = false;
        uint32_t drawnView = 0;
        ComPtr<ID3D12DescriptorHeap> srvUavHeap, clearCpuHeap;
        ComPtr<ID3D12QueryHeap> queryHeap, invocationHeap;
        ComPtr<ID3D12Resource> queryReadback;
        ComPtr<ID3D12Resource> constantBuffer, neeTriangleBuffer;
        DxrScene::EmissionRows previousLenses{};
        DxrScene::EmissionRows lensRows[FrameSlots]{};
        uint32_t lensSample = 0;

        std::array<Protocol::Light, 64> previousLamps{};
        uint32_t previousLampCount = 0;
        std::array<Protocol::EmissiveDraw, Protocol::MaxEmissiveDraws> previousSigns{};
        float previousNight = 0.f;

        void MapEmitters(const Constants& cb, uint32_t count, EmissionHistory& changes)
        {
            // The nearest 64 apertures reorder independently of the shadow
            // reservoirs. Compare the rendered light, excluding reservoir IDs.
            for (uint32_t i = 0; i < count; ++i)
            {
                auto lamp = cb.lights[cb.lampIndices[i]];
                lamp.Flags &= ~Protocol::LightFlags::VolumeMask;
                if (lamp.Flags & (Protocol::LightFlags::Emergency | Protocol::LightFlags::MovingSource)) continue;
                for (uint32_t j = 0; j < previousLampCount; ++j)
                    if (std::memcmp(&lamp, &previousLamps[j], offsetof(Protocol::Light, Pad)) == 0)
                    {
                        changes.lamps[i] = j + 1u;
                        break;
                    }
            }
            for (uint32_t i = 0; i < count; ++i)
            {
                previousLamps[i] = cb.lights[cb.lampIndices[i]];
                previousLamps[i].Flags &= ~Protocol::LightFlags::VolumeMask;
            }
            previousLampCount = count;

            // Include transitions back to the original material when a draw
            // expires or becomes ambiguous. Keep the game-side sampler hint.
            for (size_t i = 0; i < previousSigns.size(); ++i)
            {
                const auto& draw = cb.emission[i];
                auto& old = previousSigns[i];
                if (!draw.Active && !old.Active) continue;
                if (draw.Active > 1.f || !draw.Active || !old.Active ||
                    std::memcmp(&draw, &old, offsetof(Protocol::EmissiveDraw, Active)) != 0)
                    changes.signs[i / 32] |= 1u << (i % 32);
                old = draw;
            }
            // Preserve smooth dusk fades. Reject jumps and the on/off edge.
            changes.night = (cb.nightEmission > 0.f) != (previousNight > 0.f) ||
                std::abs(cb.nightEmission - previousNight) > 0.03f;
            previousNight = cb.nightEmission;
        }

        void* mappedConstants = nullptr;
        void* mappedNeeTriangles = nullptr;
        uint64_t timestampFreq = 0;
        UINT slot = 0;
        float targetAtSubmit[FrameSlots]{};
        UINT widthAtSubmit[FrameSlots]{}, heightAtSubmit[FrameSlots]{};
        bool timingWritten[FrameSlots]{};
        bool timingGlass[FrameSlots]{}, timingLighting[FrameSlots]{};
        double timingSumsMs[TimestampsPerFrame - 1]{};
        uint32_t timingSamples = 0;

        ComPtr<ID3D12Resource> reflectionGuide, reflectionMotion, lightingDelta, litComposite;
        ComPtr<ID3D12Resource> mirrorLayer;
        ComPtr<ID3D12Resource> historyA, historyB, geometryA, geometryB;
        ComPtr<ID3D12Resource> radianceCache;

        UINT descriptorSize = 0;
        uint32_t texWidth = 0, texHeight = 0, activeWidth = 0, activeHeight = 0;
        ComPtr<ID3D12Resource> fastLighting, oldFastLighting, blockers;
        bool blockersValid = false, blockersFailed = false;
        ComPtr<ID3D12Resource> previousLighting, lightingSurface, previousSurface;
        ComPtr<ID3D12Resource> giReservoirs, oldGiReservoirs;
        ComPtr<ID3D12Resource> receivers;
        bool receiverFailed = false;
        bool giFailed = false, lastGi = false;
        ComPtr<ID3D12Resource> probes, nextProbes, froxels, reservoirs, previousReservoirs;
        bool probeReady = false;
        ComPtr<ID3D12Resource> fogCells, oldFogCells;
        bool fogCacheFailed = false, layerHistoryFailed = false;
        ComPtr<ID3D12Resource> layerHistory, retiredLayers[FrameSlots];
        bool compactLayersOnly = false;
        Protocol::CameraPathPolicy pathPolicy{};
        UINT filmCapacity = 0, cameraDiagnostic = 0, samplingDomains = DefaultDomains;
        float lastFogSlices = 0.f;
        ComPtr<ID3D12PipelineState> psoProbes, psoFog, psoBuildGrid;
        ComPtr<ID3D12Resource> lightGrid;
        bool gridReady = false;
        uint64_t lastLightGridHash = 0;
        float gridAnchor[3]{};
        ComPtr<ID3D12PipelineState> psoWater, classifyWater;
        bool waterProbeReady[FrameSlots]{};
        bool waterTilesFailed = false, waterDetected = false;
        ComPtr<ID3D12Resource> waterDelta, previousWater, waterNormals, previousWaterNormals;
        bool waterFailed = false;
        uint32_t lastWater = 0;
        float waterEye[3]{}, waterForward[3]{};
        uint32_t unavailable = 0;
        ComPtr<ID3D12Resource> glassHitDistance;
        bool wroteMotion = false, previousGlass = false;
        uint32_t parity = 0;
        uint32_t sceneEpoch = 0;
        bool initialized = false;
        bool failed = false;
        bool hasHistory = false;
        uint32_t lastCellKeys[256]{};
        float lastGridXY[2]{};
        bool haveCellKeys = false;
        uint32_t lastFrame = 0, lastSampling = 0, lastLightingEpoch = 0, lastQualityFlags = 0;
        bool lastEnvironment = false, reportedEnvironment = false;
        bool cacheCleared = false;
        bool glassFailed = false, lightingFailed = false;

        static void Check(HRESULT hr, const char* msg)
        {
            if (FAILED(hr))
            {
                char buf[256];
                std::snprintf(buf, sizeof(buf), "%s (0x%08X)", msg, static_cast<unsigned>(hr));
                throw std::runtime_error(buf);
            }
        }

        D3D12_CPU_DESCRIPTOR_HANDLE CpuHandle(UINT index) const
        {
            auto h = srvUavHeap->GetCPUDescriptorHandleForHeapStart();
            h.ptr += SIZE_T(slot * DescriptorCount + index) * descriptorSize;
            return h;
        }

        D3D12_GPU_DESCRIPTOR_HANDLE GpuHandle(UINT index) const
        {
            auto h = srvUavHeap->GetGPUDescriptorHandleForHeapStart();
            h.ptr += UINT64(slot * DescriptorCount + index) * descriptorSize;
            return h;
        }

        static void UavBarrier(ID3D12GraphicsCommandList* cmd, ID3D12Resource* resource)
        {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            b.UAV.pResource = resource;
            cmd->ResourceBarrier(1, &b);
        }

        ComPtr<ID3D12Resource> CreateUavTexture(UINT w, UINT h, DXGI_FORMAT fmt, UINT16 depth = 1)
        {
            const D3D12_HEAP_PROPERTIES heap{ D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1 };
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = depth > 1 ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            desc.Width = w;
            desc.Height = h;
            desc.DepthOrArraySize = depth;
            desc.MipLevels = 1;
            desc.Format = fmt;
            desc.SampleDesc.Count = 1;
            desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            ComPtr<ID3D12Resource> tex;
            Check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&tex)),
                "could not create DXR reflection texture");
            return tex;
        }

        template<size_t N>
        bool Pipeline(ComPtr<ID3D12PipelineState>& target, LogFunction log, const char* stage, const unsigned char (&code)[N])
        {
            const bool ready = compiler.Poll(target, device, rootSig.Get(), adapterKey, rootHash, pipelineFlags, log, stage, code);
            if (!ready) pipelinesPending = true;
            return ready;
        }

        bool PrepareCore(LogFunction log)
        {
            bool ready = true;
            if (indirect)
            {
                try
                {
                    ready &= Pipeline(resetTiles, log, "ResetTiles", DxrResetTilesShader);
                    ready &= Pipeline(classify, log, "Classify", DxrClassifyShader);
                    ready &= Pipeline(tileArgs, log, "TileArgs", DxrTileArgsShader);
                }
                catch (const std::exception& ex)
                {
                    indirect.Reset();
                    counters.Reset();
                    log("Optional DXR tile pipeline: %s", ex.what());
                }
            }
            if (!compactTrace)
            {
                try
                {
                    // RADV startup can stall before the full Trace PSO returns.
                    // Keep the full material model and use ordinary light lists.
                    if (directTrace) ready &= Pipeline(psoTrace, log, "DirectTrace", DxrDirectTraceShader);
                    else ready &= Pipeline(psoTrace, log, "Trace", DxrTraceShader);
                }
                catch (const std::runtime_error& ex)
                {
                    if (FAILED(device->GetDeviceRemovedReason())) throw;
                    compactTrace = true;
                    log("%s. Retrying with compact reflection shading", ex.what());
                }
            }
            if (compactTrace) ready &= Pipeline(psoTrace, log, "CompactTrace", DxrCompactTraceShader);
            ready &= Pipeline(psoFill, log, "FillReflection", DxrFillReflectionShader);
            ready &= Pipeline(psoTemporal, log, "Temporal", DxrTemporalShader);
            ready &= Pipeline(psoFilter, log, "Filter", DxrFilterShader);
            coreReady = ready;
            return ready;
        }

        void ClearOutput(ID3D12GraphicsCommandList* cmd, ID3D12Resource* resource, UINT index)
        {
            ID3D12DescriptorHeap* heaps[] = { srvUavHeap.Get() };
            cmd->SetDescriptorHeaps(1, heaps);
            auto clear = clearCpuHeap->GetCPUDescriptorHandleForHeapStart();
            clear.ptr += SIZE_T(1 + (index == 7)) * descriptorSize;
            D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
            view.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            device->CreateUnorderedAccessView(resource, nullptr, &view, clear);
            device->CreateUnorderedAccessView(resource, nullptr, &view, CpuHandle(UavBase + index));
            const float zero[4]{};
            cmd->ClearUnorderedAccessViewFloat(GpuHandle(UavBase + index), clear, resource, zero, 0, nullptr);
            UavBarrier(cmd, resource);
        }

        void ReadCounters(LogFunction log)
        {
            const bool probe = waterProbeReady[slot], profile = counterReady[slot];
            if (!profile && !probe) return;
            waterProbeReady[slot] = counterReady[slot] = false;
            const size_t offset = slot * ReadbackBytes;
            D3D12_RANGE range{ offset, offset + (lensReady[slot] ? ReadbackBytes : EventBytes) };
            void* data{};
            if (FAILED(counters->Map(0, &range, &data)))
            {
                if (probe) waterDetected = true; // direct warmup if readback is unavailable
                return;
            }
            const auto* words = static_cast<const uint32_t*>(data) + slot * HeaderWords;
            if (lensReady[slot] && lensSample++ % 12u == 0u)
            {
                log("DXR lenses frame %u: receivers %u SSR skips %u primary %u", lensFrames[slot], words[9], words[1], words[2]);
                for (unsigned i = 0; i < 64; ++i)
                {
                    const auto& row = lensRows[slot][i];
                    const auto* report = words + EventCount + i * LensWords;
                    if (!row.owner) continue;
                    uint32_t bright = 0;
                    for (unsigned c = 0; c < 15; ++c)
                        if (row.values[c] > 1.f) bright |= 1u << c;
                    if (!report[0] && !(bright & 0x3ffeu)) continue;
                    log("DXR lenses frame %u owner %08X row %u bright %04X hit %04X visible %04X powered %04X textured %04X",
                        lensFrames[slot], row.owner, i + 1u, bright, report[0], report[1], report[2], report[3]);
                    for (unsigned c = 0; c < 15; ++c)
                    {
                        const auto pixel = report[4 + c];
                        if (!pixel) continue;
                        log("DXR lens frame %u owner %08X channel %u value %.3f peak %.3f pixel %u,%u",
                            lensFrames[slot], row.owner, c, row.values[c], std::exp2((int(pixel >> 24) - 128) / 8.0),
                            pixel & 4095u, (pixel >> 12) & 4095u);
                    }
                }
            }
            if (probe && !waterDetected && words[WaterCount])
            {
                waterDetected = true;
                log("DXR water detected in %u tiles", words[WaterCount]);
            }
            if (profile)
                for (UINT i = 0; i < EventCount; ++i) events[i] += words[i];
            const D3D12_RANGE none{};
            counters->Unmap(0, &none);
            if (!profile || ++profiles < 300) return;
            log("DXR per frame: %llu compacted tiles, %llu receivers, %.1f%% covered by SSR, rays %llu primary, "
                "%llu glass visibility, %llu glass reflection, %llu diffuse/AO, %llu shadows, %llu emissive, %.1f%% cache hits (%llu probes)",
                events[0]/profiles, events[9]/profiles, events[9] ? events[1]*100.0/events[9] : 0.0,
                events[2]/profiles, events[3]/profiles, events[10]/profiles, events[4]/profiles, events[5]/profiles,
                events[8]/profiles, events[7] ? events[6]*100.0/events[7] : 0.0, events[7]/profiles);
            log("DXR reuse per frame: surface %llu/%llu, hybrid skips %llu, stable tile skips %llu, GI links %llu/%llu, specular rays %llu, lighting skips %llu, world sun hits %llu",
                events[54]/profiles, events[53]/profiles, events[55]/profiles, events[56]/profiles,
                events[58]/profiles, events[57]/profiles, events[59]/profiles, events[60]/profiles, events[61]/profiles);
            log("DXR adaptive GI per frame: %llu cells with fewer candidates, %llu with more",
                events[62]/profiles, events[63]/profiles);
            if (events[27] || events[31])
                log("DXR environment per frame: %llu eligible, %llu sky skips, %llu facade skips, %llu bounded rays, %llu rejected or unavailable",
                    events[27]/profiles, events[28]/profiles, events[29]/profiles, events[30]/profiles, events[31]/profiles);
            if (events[33])
                log("DXR vehicle environment per frame: %llu candidates, %llu bounded sky rays, %llu bounded facade rays",
                    events[33]/profiles, events[34]/profiles, events[35]/profiles);
            if (events[16])
                log("DXR light history per frame: %llu candidates, %llu unmatched, %llu merged (%llu after reordering)",
                    events[16]/profiles, events[17]/profiles, events[18]/profiles, events[19]/profiles);
            if (events[24])
                log("DXR GI per frame: %llu fresh paths, %llu history candidates, %llu reused after visibility",
                    events[24]/profiles, events[25]/profiles, events[26]/profiles);
            if (events[20] || events[22])
                log("DXR sign sampling per frame: %llu triangle rays (%llu lit), %llu bounds rays (%llu lit), %llu visibility queries, %llu avoided",
                    events[20]/profiles, events[21]/profiles, events[22]/profiles, events[23]/profiles,
                    events[32]/profiles, (events[20] + events[22] - events[32])/profiles);
            if (events[40])
                log("DXR cached local shadows per frame: %.0f queries, %.0f verified opaque blockers",
                    double(events[40])/profiles, double(events[41])/profiles);
            if (events[50])
                log("DXR secondary shadow grid per frame: %.0f segments, %.0f verified opaque blockers",
                    double(events[50])/profiles, double(events[51])/profiles);
            if (events[46] || events[48])
                log("DXR volume cache per frame: %.0f/%.0f reflected samples, %.0f fresh reservoirs, %.0f merged candidates",
                    double(events[47])/profiles, double(events[46])/profiles, double(events[48])/profiles, double(events[49])/profiles);
            if (events[44])
                log("DXR sun segments per frame: %.0f tested, %.0f verified opaque blockers, %.0f traversals",
                    double(events[44])/profiles, double(events[45])/profiles, double(events[44]-events[45])/profiles);
            if (events[42])
                log("DXR volume shadows per frame: %.0f segments, %.0f traversals avoided",
                    double(events[42])/profiles, double(events[43])/profiles);
            if (events[36] || events[38])
                log("DXR empty segments per frame: glass %.0f/%.0f, emitters %.0f/%.0f",
                    double(events[37])/profiles, double(events[36])/profiles, double(events[39])/profiles, double(events[38])/profiles);
            if (events[11] || events[WaterCount])
                log("DXR water per frame: %.1f occupied tiles, %llu samples, %llu reflection rays, %llu shadow rays, %llu refraction rays, %llu bottom hits",
                    double(events[WaterCount])/profiles, events[11]/profiles, events[12]/profiles, events[13]/profiles, events[14]/profiles, events[15]/profiles);
            std::fill_n(events, EventCount, 0ull);
            profiles = 0;
        }

        void ReadTimings(LogFunction log)
        {
            if (!queryReadback || !timestampFreq || !timingWritten[slot])
                return;
            timingWritten[slot] = false;
            const UINT qBase = slot * RasterTicks;
            const D3D12_RANGE range{ SIZE_T(qBase) * sizeof(uint64_t), SIZE_T(qBase + TimestampsPerFrame) * sizeof(uint64_t) };
            void* mapped = nullptr;
            if (FAILED(queryReadback->Map(0, &range, &mapped)) || !mapped)
                return;
            const auto* ticks = static_cast<const uint64_t*>(mapped) + qBase;
            const double toMs = 1000.0 / double(timestampFreq);
            const UINT measured = timingLighting[slot] ? TimestampsPerFrame - 1 : (timingGlass[slot] ? 5 : 4);
            double total = 0;
            for (UINT i = 0; i < measured; ++i)
            {
                if (ticks[i + 1] >= ticks[i])
                {
                    const double ms = double(ticks[i + 1] - ticks[i]) * toMs;
                    timingSumsMs[i] += ms;
                    total += ms;
                }
            }
            const D3D12_RANGE noWrite{ 0, 0 };
            queryReadback->Unmap(0, &noWrite);
            // Measure actual DXR submissions, never generated frames or presentation waits.
            // Normalize each sample by its submitted budget so moving targets cannot starve this window.
            if (target > 0 && targetAtSubmit[slot] > 0 && widthAtSubmit[slot] == activeWidth &&
                heightAtSubmit[slot] == activeHeight && total > 0 && total < 150)
            {
                budgetSum += total / targetAtSubmit[slot];
                if (++budgetSamples >= 30)
                {
                    const double ratio = budgetSum / budgetSamples;
                    // Ease back into higher quality near the target. Large
                    // headroom still releases a full step each window.
                    const float step = ratio > 1.08 ? 0.125f : ratio < 0.78 ? -0.125f : ratio < 0.92 ? -0.0625f : 0.f;
                    pressure = std::clamp(pressure + step, 0.f, 1.f);
                    budgetSum = 0;
                    budgetSamples = 0;
                }
            }
            gpuMs[timingSamples] = total;
            ++timingSamples;
            if (timingSamples >= 300)
            {
                const double inv = 1.0 / double(timingSamples);
                const double tTrace = timingSumsMs[0] * inv;
                const double tFill = timingSumsMs[1] * inv;
                const double tTemp = timingSumsMs[2] * inv;
                const double tFilter = timingSumsMs[3] * inv;
                const double tGlass = timingSumsMs[4] * inv;
                const double tLighting = (timingSumsMs[5] + timingSumsMs[6] + timingSumsMs[7] +
                    timingSumsMs[8] + timingSumsMs[9] + timingSumsMs[10]) * inv;
                log("DXR GPU (%u frames avg): total %.2f ms (trace %.2f, fill %.2f, temporal %.2f, filter %.2f, glass %.2f, lighting %.2f)",
                    timingSamples, tTrace + tFill + tTemp + tFilter + tGlass + tLighting, tTrace, tFill, tTemp, tFilter, tGlass, tLighting);
                if (tLighting > 0)
                    log("DXR lighting GPU avg ms: probes %.2f, fog %.2f, surface %.2f, water %.2f, resolve %.2f (surface includes diffuse traversal %.2f)",
                        timingSumsMs[5] * inv, timingSumsMs[6] * inv, (timingSumsMs[7] + timingSumsMs[8]) * inv,
                        timingSumsMs[9] * inv, timingSumsMs[10] * inv, timingSumsMs[7] * inv);
                std::sort(gpuMs, gpuMs + timingSamples);
                log("DXR GPU p95 %.2f ms p99 %.2f ms, target %.2f ms, pressure %.3f",
                    gpuMs[284], gpuMs[296], target, pressure);
                for (auto& s : timingSumsMs)
                    s = 0.0;
                timingSamples = 0;
            }
        }

        void Init(ID3D12Device5* dev, ID3D12CommandQueue* queue, LogFunction log)
        {
            device = dev;
            descriptorSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

            // Root signature: b0/b1/b2 CBVs + SRV and UAV tables
            D3D12_DESCRIPTOR_RANGE srvRange{};
            srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            srvRange.NumDescriptors = SrvCount;
            srvRange.BaseShaderRegister = 0;

            D3D12_DESCRIPTOR_RANGE uavRange{};
            uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            uavRange.NumDescriptors = UavCount;
            uavRange.BaseShaderRegister = 0;

            D3D12_DESCRIPTOR_RANGE bindlessRange{};
            bindlessRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            bindlessRange.NumDescriptors = BindlessCount;
            bindlessRange.BaseShaderRegister = 0;
            bindlessRange.RegisterSpace = 1;

            D3D12_ROOT_PARAMETER params[7]{};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            params[0].Descriptor.ShaderRegister = 0;
            params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[1].DescriptorTable = { 1, &srvRange };
            params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[2].DescriptorTable = { 1, &uavRange };
            params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

            D3D12_ROOT_SIGNATURE_DESC rsDesc{};
            params[3] = params[0];
            params[3].Descriptor.ShaderRegister = 1;
            params[4] = params[0];
            params[4].Descriptor.ShaderRegister = 2;
            params[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[5].DescriptorTable = { 1, &bindlessRange };
            params[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            params[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            params[6].Constants = {3,0,1};
            rsDesc.NumParameters = 7;
            rsDesc.pParameters = params;
            D3D12_STATIC_SAMPLER_DESC samplers[3]{};
            samplers[0].Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
            samplers[0].AddressU = samplers[0].AddressV = samplers[0].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            samplers[0].MaxAnisotropy = 1;
            samplers[0].ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
            samplers[0].ShaderRegister = 0;
            samplers[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            samplers[1].Filter = D3D12_FILTER_ANISOTROPIC;
            samplers[1].AddressU = samplers[1].AddressV = samplers[1].AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
            samplers[1].MaxAnisotropy = 16;
            samplers[1].ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
            samplers[1].MaxLOD = D3D12_FLOAT32_MAX;
            samplers[1].ShaderRegister = 1;
            samplers[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            samplers[2].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
            samplers[2].AddressU = samplers[2].AddressV = samplers[2].AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
            samplers[2].MaxAnisotropy = 1;
            samplers[2].ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
            samplers[2].MaxLOD = D3D12_FLOAT32_MAX;
            samplers[2].ShaderRegister = 2;
            samplers[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            rsDesc.NumStaticSamplers = 3;
            rsDesc.pStaticSamplers = samplers;
            ComPtr<ID3DBlob> blob, err;
            Check(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err), "could not serialize DXR root signature");
            rootHash = PipelineCache::Hash(blob->GetBufferPointer(), blob->GetBufferSize());
            Check(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&rootSig)), "could not create DXR root signature");

#ifdef FF_DXR_OMM
            if (DxrScene::SupportsOpacityMaps(device))
                pipelineFlags = D3D12_PIPELINE_STATE_FLAG_RAYQUERY_ALLOW_OPACITY_MICROMAPS_ON_PRE_SM69_SHADERS;
#endif
            try
            {
                D3D12_INDIRECT_ARGUMENT_DESC arg{};
                arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
                D3D12_COMMAND_SIGNATURE_DESC sig{ sizeof(D3D12_DISPATCH_ARGUMENTS), 1, &arg, 0 };
                Check(device->CreateCommandSignature(&sig, nullptr, IID_PPV_ARGS(&indirect)), "DXR indirect dispatch");
                counters = MakeBuffer(ReadbackBytes * FrameSlots, true);
            }
            catch (const std::exception& e) { log("Optional DXR tile pipeline: %s", e.what()); }
            D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
            heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            heapDesc.NumDescriptors = DescriptorCount * FrameSlots;
            heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            Check(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&srvUavHeap)), "could not create DXR descriptor heap");

            std::fill_n(bindlessInitialized, FrameSlots, false);
            heapDesc.NumDescriptors = 3; // cache, reflection, storefront
            heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
            Check(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&clearCpuHeap)), "could not create DXR clear heap");

            // Constant buffer (256-byte aligned)
            const D3D12_HEAP_PROPERTIES uploadHeap{ D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1 };
            D3D12_RESOURCE_DESC cbDesc{};
            cbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            cbDesc.Width = ConstantStride * FrameSlots;
            cbDesc.Height = 1;
            cbDesc.DepthOrArraySize = 1;
            cbDesc.MipLevels = 1;
            cbDesc.SampleDesc.Count = 1;
            cbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            Check(device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &cbDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&constantBuffer)),
                "could not create DXR constant buffer");
            const D3D12_RANGE noRead{ 0, 0 };
            Check(constantBuffer->Map(0, &noRead, &mappedConstants), "could not map DXR constant buffer");
            cbDesc.Width = sizeof(nee.triangles) * FrameSlots;
            Check(device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &cbDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&neeTriangleBuffer)),
                "could not create DXR NEE triangle buffer");
            Check(neeTriangleBuffer->Map(0, &noRead, &mappedNeeTriangles), "could not map DXR NEE triangle buffer");
            std::fill_n(uploadedNeeVersion, FrameSlots, uint64_t(0));

            radianceCache = CreateUavTexture(RadianceWidth, RadianceHeight, DXGI_FORMAT_R32_UINT);
            D3D12_UNORDERED_ACCESS_VIEW_DESC cacheUav{};
            cacheUav.Format = DXGI_FORMAT_R32_UINT;
            cacheUav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            device->CreateUnorderedAccessView(radianceCache.Get(), nullptr, &cacheUav, clearCpuHeap->GetCPUDescriptorHandleForHeapStart());
            auto cacheDescriptor = srvUavHeap->GetCPUDescriptorHandleForHeapStart();
            cacheDescriptor.ptr += SIZE_T(RadianceCacheSlot) * descriptorSize;
            for (UINT i = 0; i < FrameSlots; ++i)
            {
                device->CreateUnorderedAccessView(radianceCache.Get(), nullptr, &cacheUav, cacheDescriptor);
                cacheDescriptor.ptr += SIZE_T(DescriptorCount) * descriptorSize;
            }

            // Optional GPU timestamp queries for per-pass timing telemetry
            if (queue && SUCCEEDED(queue->GetTimestampFrequency(&timestampFreq)) && timestampFreq > 0)
            {
                D3D12_QUERY_HEAP_DESC qhDesc{};
                qhDesc.Type = D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS;
                qhDesc.Count = SplitTicks*FrameSlots;
                if (FAILED(device->CreateQueryHeap(&qhDesc,IID_PPV_ARGS(&invocationHeap))))
                    invocationHeap.Reset();
                qhDesc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
                qhDesc.Count = (RasterTicks + ComputeTicks + LampTicks + ProbeTicks + SplitTicks + FinalTicks) * FrameSlots;
                if (SUCCEEDED(device->CreateQueryHeap(&qhDesc, IID_PPV_ARGS(&queryHeap))))
                {
                    const D3D12_HEAP_PROPERTIES rbHeap{ D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1 };
                    D3D12_RESOURCE_DESC rbDesc{};
                    rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                    rbDesc.Width = uint64_t(qhDesc.Count) * sizeof(uint64_t);
                    rbDesc.Height = 1;
                    rbDesc.DepthOrArraySize = 1;
                    rbDesc.MipLevels = 1;
                    rbDesc.SampleDesc.Count = 1;
                    rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                    if (FAILED(device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&queryReadback))))
                        queryHeap.Reset();
                }
            }
            cacheCleared = false;
            initialized = true;
        }

        #include "dxrraster.inl"

        void ReleaseSizeDependent()
        {
            raster = RasterState{};
            workList.Reset();
            dispatchArgs.Reset();
            reflectionGuide.Reset();
            reflectionMotion.Reset();
            lightingDelta.Reset();
            litComposite.Reset();
            previousLighting.Reset();
            lightingSurface.Reset();
            previousSurface.Reset();
            blockers.Reset();
            blockersValid = blockersFailed = false;
            fastLighting.Reset();
            oldFastLighting.Reset();
            probes.Reset();
            nextProbes.Reset();
            probeReady = false;
            froxels.Reset();
            layerHistory.Reset();
            for (auto& old : retiredLayers) old.Reset();
            compactLayersOnly = false;
            filmCapacity = 0;
            layerHistoryFailed = false;
            fogCells.Reset();
            oldFogCells.Reset();
            lastFogSlices = 0.f;
            fogCacheFailed = false;
            waterDelta.Reset();
            previousWater.Reset();
            waterNormals.Reset();
            previousWaterNormals.Reset();
            waterFailed = false;
            lastWater = 0;
            reservoirs.Reset();
            previousReservoirs.Reset();
            giReservoirs.Reset();
            oldGiReservoirs.Reset();
            receivers.Reset();
            receiverFailed = false;
            giFailed = lastGi = false;
            unavailable = 0;
            glassHitDistance.Reset();
            previousGlass=false;
            mirrorLayer.Reset();
            historyA.Reset();
            historyB.Reset();
            geometryA.Reset();
            geometryB.Reset();
            texWidth = texHeight = 0;
            hasHistory = false;
        }

        ComPtr<ID3D12Resource> MakeBuffer(UINT bytes, bool readback = false)
        {
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = readback ? D3D12_HEAP_TYPE_READBACK : D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            d.Width = bytes;
            d.Height = 1;
            d.DepthOrArraySize = d.MipLevels = 1;
            d.SampleDesc.Count = 1;
            d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            d.Flags = readback ? D3D12_RESOURCE_FLAG_NONE : D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            ComPtr<ID3D12Resource> result;
            Check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d,
                readback ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                IID_PPV_ARGS(&result)), "DXR tile storage");
            return result;
        }

        static void BufferUse(ID3D12GraphicsCommandList* cmd, ID3D12Resource* buffer, D3D12_RESOURCE_STATES state,
            bool restore, D3D12_RESOURCE_STATES initial = D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
        {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = buffer;
            b.Transition.StateBefore = initial;
            b.Transition.StateAfter = state;
            if (restore) std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            cmd->ResourceBarrier(1, &b);
        }

        void CreateReflectionTargets(uint32_t w, uint32_t h)
        {
            reflectionMotion = CreateUavTexture(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT);
            reflectionGuide = CreateUavTexture(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT);
            historyA = CreateUavTexture(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT);
            historyB = CreateUavTexture(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT);
            geometryA = CreateUavTexture(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT);
            geometryB = CreateUavTexture(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT);
            hasHistory = false;
        }

        // The first EventCount words are profiling counters even in water-only mode.
        void CreateTileBuffers(uint32_t w, uint32_t h)
        {
            if (indirect)
            {
                try
                {
                    const UINT waterTiles = ((w + 15) / 16) * ((h + 15) / 16);
                    workList = MakeBuffer(4 * (HeaderWords + 4 * ((w + 7) / 8) * ((h + 7) / 8) + waterTiles));
                    dispatchArgs = MakeBuffer(2 * sizeof(D3D12_DISPATCH_ARGUMENTS));
                }
                catch (const std::exception&)
                {
                    workList.Reset();
                    dispatchArgs.Reset();
                }
            }
        }

        void WriteDescriptors(const DxrScene::Scene& scene, ID3D12Resource* color, ID3D12Resource* depth,
            ID3D12Resource* normal, ID3D12Resource* specular, ID3D12Resource* ssr, ID3D12Resource* output,
            ID3D12Resource* glass, ID3D12Resource* glassColor, ID3D12Resource* diffuse, ID3D12Resource* material, ID3D12Resource* water, ID3D12Resource* environment, ID3D12Resource* motion, ID3D12Resource* reactive,
            ID3D12Resource* nativeOutput, bool rasterGuides)
        {
            // t0: TLAS
            D3D12_SHADER_RESOURCE_VIEW_DESC tlasSrv{};
            tlasSrv.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
            tlasSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            tlasSrv.RaytracingAccelerationStructure.Location = scene.Top()->GetGPUVirtualAddress();
            device->CreateShaderResourceView(nullptr, &tlasSrv, CpuHandle(0));
            tlasSrv.RaytracingAccelerationStructure.Location = scene.PaneTop()->GetGPUVirtualAddress();
            device->CreateShaderResourceView(nullptr, &tlasSrv, CpuHandle(17));
            tlasSrv.RaytracingAccelerationStructure.Location = scene.EmitterTop()->GetGPUVirtualAddress();
            device->CreateShaderResourceView(nullptr, &tlasSrv, CpuHandle(18));

            tlasSrv.RaytracingAccelerationStructure.Location = scene.ShadowTop()->GetGPUVirtualAddress();
            device->CreateShaderResourceView(nullptr, &tlasSrv, CpuHandle(19));

            auto makeTexSrv = [&](UINT slot, ID3D12Resource* res, DXGI_FORMAT fmt)
            {
                D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
                desc.Format = fmt;
                desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                desc.Texture2D.MipLevels = 1;
                device->CreateShaderResourceView(res, &desc, CpuHandle(slot));
            };
            makeTexSrv(21, raster.visibility.Get(), DXGI_FORMAT_R32G32B32A32_UINT);
            {
                D3D12_SHADER_RESOURCE_VIEW_DESC bd{};
                bd.Format = DXGI_FORMAT_UNKNOWN;
                bd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                bd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                bd.Buffer.NumElements = Protocol::MaxBillboards;
                bd.Buffer.StructureByteStride = sizeof(Protocol::Billboard);
                device->CreateShaderResourceView(scene.BillboardBuffer(), &bd, CpuHandle(22));
            }
            makeTexSrv(23, hudOverlay, DXGI_FORMAT_B8G8R8A8_UNORM);
            {
                D3D12_SHADER_RESOURCE_VIEW_DESC d3{};
                d3.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                d3.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
                d3.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                d3.Texture3D.MipLevels = 1;
                device->CreateShaderResourceView(raster.cloudBaseVol.Get(), &d3, CpuHandle(24));
                device->CreateShaderResourceView(raster.cloudDetailVol.Get(), &d3, CpuHandle(25));
            }
            makeTexSrv(26, raster.skyCloudLutTex.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexSrv(27, raster.skyTransmittanceLut.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            const bool nrdReady = raster.nrdReady;
            makeTexSrv(28, nrdReady ? nrd.outDiffRadHit.resource.Get() : nullptr, DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexSrv(29, nrdReady ? nrd.outSpecRadHit.resource.Get() : nullptr, DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexSrv(30, raster.farTarget.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexSrv(31, nrdReady ? nrd.outShadow.resource.Get() : nullptr, DXGI_FORMAT_R8_UNORM);
            {
                D3D12_SHADER_RESOURCE_VIEW_DESC nd{};
                nd.Format = DXGI_FORMAT_UNKNOWN;
                nd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                nd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                nd.Buffer.FirstElement = slot * NeeCache::Capacity;
                nd.Buffer.NumElements = NeeCache::Capacity;
                nd.Buffer.StructureByteStride = sizeof(NeeCache::Triangle);
                device->CreateShaderResourceView(neeTriangleBuffer.Get(), &nd, CpuHandle(32));
            }
            if (uploadedBindlessVersion[slot] != scene.BindlessVersion() || !bindlessInitialized[slot])
            {
                uploadedBindlessVersion[slot] = scene.BindlessVersion();
                for (UINT bi = 0; bi < BindlessCount; ++bi)
                {
                    const uint32_t ver = scene.BindlessSlotVersion(bi);
                    if (bindlessInitialized[slot] && uploadedBindlessSlots[slot][bi] == ver)
                        continue;
                    uploadedBindlessSlots[slot][bi] = ver;
                    ID3D12Resource* bt = scene.BindlessTexture(bi);
                    D3D12_SHADER_RESOURCE_VIEW_DESC bd{};
                    bd.Format = bt ? scene.BindlessFormat(bi) : DXGI_FORMAT_R8G8B8A8_UNORM;
                    bd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                    bd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    bd.Texture2D.MipLevels = bt ? UINT(-1) : 1u;
                    device->CreateShaderResourceView(bt, &bd, CpuHandle(BindlessBase + bi));
                }
                bindlessInitialized[slot] = true;
            }
            makeTexSrv(1, depth, DXGI_FORMAT_R32_FLOAT);
            makeTexSrv(2, color, DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexSrv(3, normal, DXGI_FORMAT_B8G8R8A8_UNORM);
            makeTexSrv(4, specular, DXGI_FORMAT_B8G8R8A8_UNORM);

            auto makeRawSrv = [&](UINT slot, ID3D12Resource* res, UINT words)
            {
                D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
                desc.Format = DXGI_FORMAT_R32_TYPELESS;
                desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                desc.Buffer.NumElements = (std::max)(words, UINT(1));
                desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
                device->CreateShaderResourceView(res, &desc, CpuHandle(slot));
            };
            makeRawSrv(5, scene.SurfaceNormals(), scene.SurfaceNormalWords());
            makeRawSrv(6, scene.InstanceMetaBuffer(), scene.PlacedInstances() * UINT(sizeof(DxrScene::InstanceMeta) / 4));
            makeRawSrv(7, scene.SurfaceUvs(), scene.SurfaceUvWords());
            makeRawSrv(8, scene.TexturePool(), scene.TexturePoolWords());
            makeTexSrv(9, ssr, DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexSrv(10, glassColor, DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexSrv(11, diffuse, DXGI_FORMAT_B8G8R8A8_UNORM);
            makeTexSrv(12, motion, DXGI_FORMAT_R16G16_FLOAT);
            makeTexSrv(13, reactive, DXGI_FORMAT_R16_FLOAT);
            makeTexSrv(14, water, DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexSrv(15, material, DXGI_FORMAT_R16_FLOAT);
            makeTexSrv(16, environment, DXGI_FORMAT_R16G16B16A16_FLOAT);

            auto makeTexUav = [&](UINT slot, ID3D12Resource* res, DXGI_FORMAT fmt)
            {
                D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
                desc.Format = fmt;
                desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                device->CreateUnorderedAccessView(res, nullptr, &desc, CpuHandle(slot));
            };
            makeTexUav(UavBase + 0, output == nativeOutput ? nullptr : output, DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 1, reflectionGuide.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 2, historyA.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 3, historyB.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 4, geometryA.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 5, geometryB.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 30, blockers.Get(), DXGI_FORMAT_R32_UINT);
            makeTexUav(UavBase + 28, fastLighting.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 29, oldFastLighting.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 27, mirrorLayer.Get(), DXGI_FORMAT_R32_UINT);
            makeTexUav(UavBase + 26, glassHitDistance.Get(), DXGI_FORMAT_R32_FLOAT);
            makeTexUav(UavBase + 7, glass, DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 8, reflectionMotion.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 9, lightingDelta.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 10, nativeOutput ? nativeOutput : litComposite.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            auto bufferView = [&](UINT index, ID3D12Resource* resource, UINT stride = 4)
            {
                D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
                view.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                view.Buffer.StructureByteStride = stride;
                view.Buffer.NumElements = resource ? UINT(resource->GetDesc().Width / stride) : 1;
                device->CreateUnorderedAccessView(resource, nullptr, &view, CpuHandle(UavBase + index));
            };
            bufferView(11, workList.Get());
            bufferView(31, lightGrid.Get());
            bufferView(35, receivers.Get(), 24);
            bufferView(36, raster.gbuffer.Get(), RasterSurfaceStride);
            makeTexSrv(33, raster.motion.Get(), DXGI_FORMAT_R16G16_FLOAT);
            makeTexSrv(34, raster.shadows.atlas.Get(), DXGI_FORMAT_R32_FLOAT);
            bufferView(37, raster.args.Get());
            bufferView(42, raster.worldCache.Get(), 16);
            bufferView(43, raster.endpoints.Get(), 4);
            bufferView(64, raster.pathStates.Get(), PathStateBytes);
            for (UINT i=0;i<3;++i) bufferView(69+i,raster.dispatchArgs[i].Get());
            bufferView(72, raster.waterJobs.Get());
            bufferView(73, raster.waterArgs.Get());
            bufferView(74, layerHistory.Get(), LayerHistoryLayout::Stride);
            bufferView(75, raster.split.hits.Get(), HitPacketBytes);
            bufferView(76, raster.split.solarArgs.Get());
            bufferView(65, raster.continuations.Get(), 4);
            bufferView(66, raster.directHistory[0].Get(), 8);
            bufferView(67, raster.directHistory[1].Get(), 8);
            bufferView(68, raster.billboardMasks.Get(), 4);
            makeTexUav(UavBase + 40, raster.deviceDepth.Get(), DXGI_FORMAT_R32_FLOAT);
            makeTexUav(UavBase + 41, raster.motion.Get(), DXGI_FORMAT_R16G16_FLOAT);
            makeTexUav(UavBase + 38, raster.history[0].Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 39, raster.history[1].Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            // Standalone diagnostics own the diffuse guide slot exclusively.
            makeTexUav(UavBase + 44, cameraDiagnostic && !raster.exportGuides ?
                raster.diagnostic.Get() : raster.diffuseAlbedo.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 45, raster.specularAlbedo.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 46, raster.normalRoughness.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 47, raster.specHistory[0].Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 48, raster.specHistory[1].Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            {
                D3D12_UNORDERED_ACCESS_VIEW_DESC u3{};
                u3.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                u3.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
                u3.Texture3D.WSize = 64;
                device->CreateUnorderedAccessView(raster.cloudBaseVol.Get(), nullptr, &u3, CpuHandle(UavBase + 49));
                u3.Texture3D.WSize = 32;
                device->CreateUnorderedAccessView(raster.cloudDetailVol.Get(), nullptr, &u3, CpuHandle(UavBase + 50));
            }
            makeTexUav(UavBase + 51, raster.skyCloudLutTex.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 52, raster.cloudsHistory[0].Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 53, raster.cloudsHistory[1].Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 54, raster.filterScratch.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 55, raster.moments[0].Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 56, raster.moments[1].Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 57, raster.skyTransmittanceLut.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 58, nrdReady ? nrd.inMv.resource.Get() : nullptr, DXGI_FORMAT_R16G16_FLOAT);
            makeTexUav(UavBase + 59, nrdReady ? nrd.inNormalRoughness.resource.Get() : nullptr, DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 60, nrdReady ? nrd.inViewZ.resource.Get() : nullptr, DXGI_FORMAT_R32_FLOAT);
            makeTexUav(UavBase + 61, nrdReady ? nrd.inDiffRadHit.resource.Get() : nullptr, DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 62, nrdReady ? nrd.inSpecRadHit.resource.Get() : nullptr, DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 63, nrdReady ? nrd.inPenumbra.resource.Get() : nullptr, DXGI_FORMAT_R16_FLOAT);
            bufferView(32, fogCells.Get(), 16);
            bufferView(33, oldFogCells.Get(), 16);
            bufferView(12, dispatchArgs.Get());
            makeTexUav(UavBase + 13, previousLighting.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 14, rasterGuides ? raster.guide.Get() : lightingSurface.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 15, rasterGuides ? raster.oldGuide.Get() : previousSurface.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 16, probes.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 34, nextProbes.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            D3D12_UNORDERED_ACCESS_VIEW_DESC fogWrite{};
            fogWrite.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            fogWrite.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
            fogWrite.Texture3D.WSize = 33;
            device->CreateUnorderedAccessView(froxels.Get(), nullptr, &fogWrite, CpuHandle(UavBase + 17));
            D3D12_SHADER_RESOURCE_VIEW_DESC fogRead{};
            fogRead.Format = fogWrite.Format;
            fogRead.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
            fogRead.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            fogRead.Texture3D.MipLevels = 1;
            device->CreateShaderResourceView(froxels.Get(), &fogRead, CpuHandle(20));
            makeTexUav(UavBase + 18, reservoirs.Get(), DXGI_FORMAT_R32_UINT);
            makeTexUav(UavBase + 19, previousReservoirs.Get(), DXGI_FORMAT_R32_UINT);
            makeTexUav(UavBase + 20, waterDelta.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 21, previousWater.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 22, waterNormals.Get(), DXGI_FORMAT_R32_UINT);
            makeTexUav(UavBase + 23, previousWaterNormals.Get(), DXGI_FORMAT_R32_UINT);
            makeTexUav(UavBase + 24, giReservoirs.Get(), DXGI_FORMAT_R32_UINT);
            makeTexUav(UavBase + 25, oldGiReservoirs.Get(), DXGI_FORMAT_R32_UINT);
        }
    };
}
