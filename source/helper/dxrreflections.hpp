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
#include "renderer/reflector.hpp"
#include "renderer/frame_pacing.hpp"
#include "renderer/ray_budget.hpp"
#include "renderer_barriers.hpp"
#include "renderer_screen.hpp"
#include "dxrflags.hlsli"
#include "dxrlightbudget.hpp"
#include "dxrpipelines.hpp"
#include "dxrlighthistory.hpp"
#include "dxrspritegroups.hpp"
#include "dxrneecache.hpp"
#include "dxrripples.hpp"
#include "nrddiffuse.hpp"

// Compiled from dxrreflections.hlsl (cs_6_5) by premake5 prebuildcommands into build/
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
#include "dxr_TraceSunShadows.h"
#include "dxr_TraceLocalShadows.h"
#include "dxr_NoBounceLighting.h"
#include "dxr_TraceDiffuseHits.h"
#include "dxr_ShadeLighting.h"
#include "dxr_NrdShadeLighting.h"
#include "dxr_ResolveLighting.h"

namespace DxrReflections
{
    namespace Protocol = RenderScene;
    static_assert(Protocol::MaxInstances <= 32768u);
    static_assert(Protocol::MaxTextureSlots <= 65535u);
    static_assert(4ull * Protocol::MaxInstances <= ShadowKeyMask);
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
        float interiorFactor;
        uint32_t changedCoverage, guideFeedback;
        float reuseDistance;
    };
    static_assert(sizeof(SceneExtras) == 16);

    // The direct frame fence covers both allocators. Submit only after the
    // SDK accepts the recording so discarded frames never publish fog work.
    template <UINT FrameSlots>
    struct AsyncFog
    {
        ComPtr<ID3D12CommandAllocator> computeAlloc[FrameSlots], tailAlloc[FrameSlots];
        ComPtr<ID3D12GraphicsCommandList> integrate, tail;
        ComPtr<ID3D12Fence> ready, done;
        uint64_t serial = 0;
        double ticksPerMs = 0;
        bool pending = false, failed = false;

        bool Prepare(ID3D12Device* dev, UINT slot)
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
            failed = false;
            return true;
        }
    };

    template <UINT FrameSlots>
    class Pass
    {
    public:
        void SetAdapter(UINT vendor, UINT id, bool radv, const wchar_t* cacheFolder, Protocol::TraceStartup* startup)
        {
            compiler.SetCacheFolder(cacheFolder);
            adapterKey = (uint64_t(vendor) << 32) | id;
            directTrace = radv;
            traceStartup = startup;
        }

        void InvalidateHistory()
        {
            hasHistory = false;
            gridReady = false;
            lastLightGridHash = 0;
            previousGlass = false;
        }

        // The SDK can reject the command list after DXR recorded its
        // clears and resolves. The slot still contains older GPU data.
        void DiscardRecording(UINT index)
        {
            InvalidateHistory();
            cacheCleared = false;
            if (index >= FrameSlots) return;
            timingQueries[index].count = volumeQueries[index].count = 0;
            counterReady[index] = lensReady[index] = waterProbeReady[index] = false;
        }

        // Configure has drained both queues. Free obsolete targets before
        // allocating the next shared textures, without discarding pipelines.
        void TrimTargets(UINT width, UINT height, bool reflections)
        {
            // Even unchanged extents may switch the presentation path.
            ResetMeasurements();
            if (width != texWidth || height != texHeight) ReleaseSizeDependent();
            else
            {
                nrdDiffuse.Release();
                if (!reflections) ReleaseReflectionTargets();
                else lightingGbuffer.Reset();
            }
        }

        bool ReflectionWritten() const { return wroteReflection; }
        bool MotionReady() const { return wroteMotion; }
        ID3D12Resource* MotionTexture() const { return reflectionMotion.Get(); }
        bool Failed() const { return failed; }
        bool PipelinesPending() const { return pipelinesPending && !failed; }

        void Release()
        {
            previousLenses = {};
            previousLampCount = 0;
            previousSigns = {};
            previousNight = 0.f;
            compiler.Cancel();
            pipelineFlags = D3D12_PIPELINE_STATE_FLAG_NONE;
            coreReady = reflectionFiltersReady = wroteReflection = wroteMotion = false;
            resetTiles.Reset();
            classify.Reset();
            tileArgs.Reset();
            indirect.Reset();
            mappedCounters = nullptr;
            counters.Reset();
            ResetMeasurements();
            lensSample = 0;
            pressure = {};
            activeWidth = activeHeight = 0;
            previousGlass = lastFeedback = false;
            psoTrace.Reset();
            psoSorted.Reset();
            tracePlan = {};
            gridFailed = false;
            lastPaths = ~0u;
            psoFill.Reset();
            psoTemporal.Reset();
            psoFilter.Reset();
            psoGlass.Reset();
            psoSunShadows.Reset();
            psoLocalShadows.Reset();
            psoNoBounce.Reset();
            psoDiffuseHits.Reset();
            psoShadeLighting.Reset();
            psoNrdShade.Reset();
            giPipelineFailed = false;
            psoProbes.Reset();
            psoFog.Reset();
            psoBuildGrid.Reset();
            lightGrid.Reset();
            gridReady = false;
            lastLightGridHash = 0;
            psoWater.Reset();
            classifyWater.Reset();
            waterTilesFailed = waterDetected = false;
            psoResolve.Reset();
            lightingFailed = false;
            rootSig.Reset();
            srvUavHeap.Reset();
            clearCpuHeap.Reset();
            queryHeap.Reset();
            queryReadback.Reset();
            mappedTicks = nullptr;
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
        }


        // True when this list wrote the optional storefront texture.
        bool Execute(ID3D12GraphicsCommandList*& cmd, AsyncFog<FrameSlots>* asyncFog, ID3D12CommandQueue* queue, UINT frameSlot, const DxrScene::Scene& scene,
            const RenderScene::DX12::ScreenInputs& inputs, const RenderScene::DX12::Targets& targets,
            const D3D12_RESOURCE_DESC& capacity, ID3D12Resource*& litColor, LogFunction log,
            Protocol::ScreenSubmission* pending = nullptr)
        {
            pipelinesPending = false;
            wroteMotion = wroteReflection = false;
            if (failed || !scene.HasTop()) return false;
            const auto* frame = scene.Frame();
            if (!frame || (frame->Flags & Protocol::ReflectionFlags::Enabled) == 0)
                return false;
            const bool reflections = (frame->Flags & Protocol::ReflectionFlags::Reflections) != 0;
            const UINT width = targets.width, height = targets.height;
            auto* const output = targets.reflection;
            auto* const glass = targets.glass;
            auto* const nativeOutput = targets.hdr;

            try
            {
                slot = frameSlot;
                const uint32_t disabled = frame->Fx.DisabledOptimizations;
                if (disabled != lastDisabled)
                {
                    log("DXR performance comparison: disabled mask %u", disabled);
                    lastDisabled = disabled;
                    ResetMeasurements();
                }
                if (!initialized)
                    Init(scene.Device5(), queue, log);
                // Queue both sets on the first frame that needs them. Surface
                // lighting alone has no dependency on the reflection PSOs.
                if (!coreReady) coreReady = PrepareCore(log);
                auto* trace = reflections ? PrepareTrace(!(disabled & Protocol::PerfDisable::Sort), log) : nullptr;
                if (reflections && !reflectionFiltersReady) reflectionFiltersReady = PrepareReflectionFilters(log);
                if (!coreReady || (reflections && (!trace || !reflectionFiltersReady)))
                {
                    // A zero alpha tells the game to use its original reflection.
                    // Never export stale UAV contents or motion while compiling.
                    InvalidateHistory();
                    if (reflections)
                    {
                        ClearOutput(cmd, output, 0);
                        wroteReflection = true;
                    }
                    if (glass) ClearOutput(cmd, glass, 7);
                    return glass != nullptr;
                }
                // A turn or an effect toggle can invalidate reprojection while
                // the same world-space wake is still in view. Capture continuity
                // before resizing screen targets clears the last water flags.
                const bool sceneChanged = sceneEpoch != frame->SceneEpoch;
                const bool consecutive = lastFrame + 1u == frame->FrameIndex;
                const bool keepWakes = hasHistory && !sceneChanged && consecutive && lastWater != 0;
                const bool sameRaster = width == activeWidth && height == activeHeight;
                activeWidth = width;
                activeHeight = height;
                if (capacity.Width != texWidth || capacity.Height != texHeight)
                {
                    ReleaseSizeDependent();
                    texWidth = UINT(capacity.Width);
                    texHeight = capacity.Height;
                    CreateTileBuffers(texWidth, texHeight);
                }
                // Lighting-only sessions need none of the six full-size reflection UAVs.
                // Keep allocated targets alive across toggles for in-flight descriptor slices.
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
                // Diagnostic views change the shader workload. Keep their
                // timings in the log, outside the quality controller.
                pressure.BeginFrame(requested, sceneChanged, hasHistory && sameRaster && !frame->Fx.Debug && !lastDebugView);
                ReadCounters(log);
                const uint32_t gpuUs = ReadTimings(log);

                if (glass && !psoGlass && !glassFailed)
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
                const bool traceGlass = glass && psoGlass;
                if (traceGlass && targets.glassHistoryAvailable && !glassHitDistance && !glassHistoryFailed)
                {
                    try
                    {
                        glassHitDistance = CreateUavTexture((std::max)(texWidth / 2,1u),
                            (std::max)(texHeight / 2,1u),DXGI_FORMAT_R32_FLOAT);
                    }
                    catch (const std::exception& ex)
                    {
                        if (FAILED(device->GetDeviceRemovedReason())) throw;
                        glassHistoryFailed = true;
                        log("DXR glass tracing every frame without history: %s",ex.what());
                    }
                }
                const bool storeGlass = traceGlass && targets.glassHistoryAvailable && glassHitDistance;
                namespace F = Protocol::ReflectionFlags;
                bool traceWater = inputs.water && frame->Water && frame->Water != Protocol::WaterFlags::GuideOnly &&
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
                bool hasMirrors = false;
                for (const auto& group : scene.Reflectors())
                    for (const auto& pane : group)
                        hasMirrors |= RenderScene::ProjectReflector(pane.Transform,frame->EyePosition,frame->WorldToClip,&mirrorTiles);
                const bool hasMedia = scene.HasMedia();
                const bool resolveColour = hasMedia || hasMirrors || (frame->Flags & F::Lighting);
                const bool wantsSurface = (frame->Flags & F::SurfaceLighting) != 0;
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
                bool lighting = !lightingFailed && (traceWater || resolveColour);
                // A standalone host can toggle reflections without draining.
                // Reuse a large buffer for either layout and retain the small
                // allocation until TrimTargets retires its descriptor slices.
                if (reflections && !gbuffer)
                    gbuffer = MakeBuffer(SurfaceWords(texWidth,texHeight,true) * sizeof(uint32_t));
                else if (lighting && wantsSurface && !gbuffer && !lightingGbuffer)
                    lightingGbuffer = MakeBuffer(SurfaceWords(texWidth,texHeight,false) * sizeof(uint32_t));
                if (lighting && ((!nativeOutput && !litComposite) || (wantsSurface && !lightingDelta)))
                {
                    try
                    {
                        if (!nativeOutput && !litComposite) litComposite = CreateUavTexture(texWidth, texHeight, DXGI_FORMAT_R16G16B16A16_FLOAT);
                        if (wantsSurface && !lightingDelta)
                        {
                            lightingDelta = CreateUavTexture((texWidth + 1) / 2, (texHeight + 1) / 2, DXGI_FORMAT_R16G16B16A16_FLOAT);
                            // History is optional on devices close to their memory budget.
                            try
                            {
                                auto halfTarget = [&] { return CreateUavTexture((texWidth + 1) / 2, (texHeight + 1) / 2, DXGI_FORMAT_R16G16B16A16_FLOAT); };
                                previousLighting = halfTarget();
                                lightingSurface = halfTarget();
                                previousSurface = halfTarget();
                            }
                            catch (const std::exception& ex)
                            {
                                previousLighting.Reset();
                                lightingSurface.Reset();
                                previousSurface.Reset();
                                log("DXR lighting using spatial filtering only: %s", ex.what());
                            }
                        }
                        const double fullBytes = litComposite ? double(texWidth) * texHeight * 8 : 0.0;
                        const double halfBytes = double(ReceiverCells(texWidth,texHeight)) * 8;
                        log("DXR lighting buffers allocated, %.1f MiB",
                            (fullBytes + halfBytes * (previousLighting ? 4 : lightingDelta ? 1 : 0)) / 1048576.0);
                    }
                    catch (const std::exception& ex)
                    {
                        lighting = false;
                        lightingFailed = true;
                        log("DXR lighting disabled: %s", ex.what());
                    }
                }

                Constants cb{};
                cb.flags = frame->Flags & ~ReuseGlass;
                cb.lightCount = (std::min)(frame->LightCount, Protocol::MaxLights);
                const auto localWork = lighting && wantsSurface ?
                    PlanLocalShadows(cb.flags & ~unavailable, frame->Lights, cb.lightCount) : LocalShadowWork{};
                ID3D12PipelineState* surfacePipeline = nullptr;
                if (lighting)
                {
                    try
                    {
                        const bool resolveReady = Pipeline(psoResolve, log, "ResolveLighting", DxrResolveLightingShader);
                        if (wantsSurface)
                        {
                            const bool shadowsReady = PrepareShadows(cb.flags, frame->SunIntensity, localWork.dispatch, log);
                            surfacePipeline = PrepareSurfaceLighting(cb.flags, (frame->Flags & F::NrdDiffuse) != 0, log);
                            if (!shadowsReady) surfacePipeline = nullptr;
                        }
                        lighting = resolveReady && (!wantsSurface || surfacePipeline);
                    }
                    catch (const std::exception& ex)
                    {
                        lighting = false;
                        lightingFailed = true;
                        log("DXR lighting disabled: %s", ex.what());
                    }
                }
                const bool surfaceLighting = lighting && wantsSurface;
                const bool diffuseGi = surfaceLighting && (cb.flags & F::DiffuseGI);

                if (lighting && traceWater && !waterDelta)
                {
                    try
                    {
                        auto half = [&](DXGI_FORMAT format) {
                            return CreateUavTexture((texWidth + 1) / 2, (texHeight + 1) / 2, format);
                        };
                        auto delta = half(DXGI_FORMAT_R16G16B16A16_FLOAT);
                        auto normals = half(DXGI_FORMAT_R32_UINT);
                        waterDelta.Swap(delta);
                        waterNormals.Swap(normals);

                        // Resolve needs both current textures, including sun visibility
                        // for caustics. Only publish the optional history as a pair.
                        auto history = half(DXGI_FORMAT_R16G16B16A16_FLOAT);
                        auto previous = half(DXGI_FORMAT_R32_UINT);
                        previousWater.Swap(history);
                        previousWaterNormals.Swap(previous);
                    }
                    catch (const std::exception& ex)
                    {
                        if (FAILED(device->GetDeviceRemovedReason())) throw;
                        if (waterDelta)
                            log("DXR water using spatial filtering only: %s", ex.what());
                        else
                        {
                            traceWater = false;
                            waterFailed = true;
                            lighting = resolveColour;
                            log("DXR water disabled: %s", ex.what());
                        }
                    }
                }

                ID3D12DescriptorHeap* heaps[] = { srvUavHeap.Get() };
                cmd->SetDescriptorHeaps(1, heaps);
                // Diagnostic colours and depths are incompatible with the
                // previous view, including the alternating storefront samples.
                if (sceneChanged || frame->Fx.Debug != lastDebugView)
                    hasHistory = false;
                const bool resetCache = sceneChanged || !cacheCleared || (frame->Flags & Protocol::ReflectionFlags::ResetCache);
                // Only the radiance table uses the wrapping frame stamp.
                if (resetCache || lastFrame / RadiancePeriod != frame->FrameIndex / RadiancePeriod)
                {
                    const UINT zeros[4] = { 0, 0, 0, 0 };
                    const auto gpuHandle = GpuHandle(RadianceCacheSlot); // u6 = radianceCache
                    const auto cpuHandle = clearCpuHeap->GetCPUDescriptorHandleForHeapStart();
                    cmd->ClearUnorderedAccessViewUint(gpuHandle, cpuHandle, radianceCache.Get(), zeros, 0, nullptr);
                    UavBarrier(cmd, radianceCache.Get());
                    cacheCleared = true;
                }

                // Update constants
                std::memcpy(cb.clipToRelativeWorld, frame->ClipToRelativeWorld, sizeof(cb.clipToRelativeWorld));
                std::memcpy(cb.eyePosition, frame->EyePosition, sizeof(frame->EyePosition));
                std::memcpy(cb.worldToClip, frame->WorldToClip, sizeof(cb.worldToClip));
                std::memcpy(cb.relativeWorldToPreviousClip, frame->RelativeWorldToPreviousClip, sizeof(cb.relativeWorldToPreviousClip));
                cb.renderSize[0] = width;
                cb.renderSize[1] = height;
                cb.frame = frame->FrameIndex;
                if (inputs.environment && Protocol::ScreenGuides::UseEnvironment(
                    frame->Flags, inputs.environmentView[3]))
                    std::memcpy(cb.environment, inputs.environmentView, sizeof(cb.environment));
                if (frame->Tickers.Count) cb.tickers = frame->Tickers;
                else cb.tickers.LensReplayMask = frame->Tickers.LensReplayMask;
                cb.waterFlags = lighting && traceWater ? frame->Water : 0u;
                float travel = 0, alignment = 0;
                for (int k = 0; k < 3; ++k)
                {
                    const float d = cb.eyePosition[k] - previousEye[k];
                    travel += d*d;
                    alignment += cb.worldToClip[3][k] * previousForward[k];
                }
                const bool tiledWater = cb.waterFlags && waterTiles;
                if (tiledWater) cb.waterHistory |= WaterTileDispatch;
                cb.waterIntensity = frame->WaterIntensity;
                cb.waterTime = float(frame->WaterTimeMs % 1000000u) * 0.001f;
                cb.parity = parity;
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
                cb.maxRayDistance = frame->MaxRayDistance;
                cb.fullRoughness = frame->FullRoughness;
                cb.screenGIRange = frame->ScreenGIRange;
                cb.screenGIRayLength = frame->ScreenGIRayLength;
                cb.glossCutoff = frame->GlossCutoff;
                cb.wetness = frame->Wetness;
                cb.nearClip = frame->NearClip;
                cb.farClip = frame->FarClip;
                cb.gridOrigin[2] = frame->CloudCover;
                cb.gridOrigin[3] = frame->ScreenGIIntensity;
                if (!lighting) cb.flags &= ~(F::Lighting | F::Reservoirs);
                // Decide before requesting the pipeline and allocating the
                // 3D integral and both incident-light histories. Either
                // extinction or direct scattering can support a volume alone.
                if (cb.flags & F::Fog)
                {
                    if (std::isfinite(frame->FogDensity) && frame->FogDensity > 0.f)
                        cb.eyePosition[3] = frame->FogDensity;
                    if (!frame->LegacyFog && std::isfinite(frame->FogLightDensity))
                        cb.fogLightDensity = std::clamp(frame->FogLightDensity, 0.f, 0.02f);
                    if (cb.eyePosition[3] == 0.f && cb.fogLightDensity == 0.f) cb.flags &= ~F::Fog;
                }
                // Keep individual optional passes independent on low-memory devices.
                auto prepare = [&](uint32_t flag, auto create)
                {
                    if (!lighting || !(cb.flags & flag)) return;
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
                    if (!probes)
                    {
                        // Release the first atlas if the second allocation throws.
                        auto previous = CreateUavTexture(ProbeAtlasWidth, ProbeAtlasHeight, DXGI_FORMAT_R16G16B16A16_FLOAT);
                        nextProbes = CreateUavTexture(ProbeAtlasWidth, ProbeAtlasHeight, DXGI_FORMAT_R16G16B16A16_FLOAT);
                        probes.Swap(previous);
                    }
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
                    if (!localWork.reservoirs || reservoirs) return;
                    auto make = [&] { return CreateUavTexture(((texWidth + 1) / 2) * 2, (texHeight + 1) / 2, DXGI_FORMAT_R32_UINT); };
                    auto first = make();
                    previousReservoirs = make();
                    reservoirs.Swap(first);
                });
                if (lighting && previousLighting) cb.flags |= 1u << 27; // FlagLightingHistory
                // Texture refreshes invalidate cached radiance. Only a new
                // scene or an explicit history cut also invalidates reprojection.
                if (sceneChanged) cb.flags &= ~F::HistoryValid;
                const bool lensView = reflections && frame->Fx.Debug == 7u && workList && counters;
                // Keep profiling and SSR classification stable throughout the view.
                // Only collect per-channel masks and peaks for frames we will log.
                if (lensView) cb.flags |= F::Profile;
                const bool captureLenses = lensView && lensSample == 0;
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
                cb.budgetPressure = (std::max)(pressure.value, sharedPressure);
                // Classify stamps every tiled frame, even at zero pressure.
                // Starting age tracking no longer invalidates all histories.
                const bool reuse = (cb.flags & Protocol::ReflectionFlags::Adaptive) || cb.budgetPressure > 0;
                cb.qualityFlags = frame->Fx.Paint.DisabledQuality;
                const bool wantMaterials = lighting && surfaceLighting &&
                    !(disabled & Protocol::PerfDisable::ReceiverMaterials);
                if (wantMaterials && !receiverMaterials && !materialsFailed)
                {
                    try
                    {
                        const UINT bytes = ReceiverCells(texWidth,texHeight) * 4u * sizeof(uint32_t);
                        receiverMaterials = MakeBuffer(bytes);
                        log("DXR receiver materials allocated, %.1f MiB", double(bytes) / 1048576.0);
                    }
                    catch (const std::exception& ex)
                    {
                        materialsFailed = true;
                        log("DXR keeping host material fallback: %s", ex.what());
                    }
                }
                const bool useMaterials = wantMaterials && receiverMaterials;
                SceneExtras extras{};
                // Both samples must be inside the unfaded lighting range.
                // Keep a margin for the rotating subpixel and camera motion.
                extras.reuseDistance = LightingReuseDistance(cb.budgetPressure,previousLightingPressure,travel);
                extras.interiorFactor = std::clamp(frame->InteriorFactor, 0.0f, 1.0f);
                // Keep the single-texture fallback small. The optional
                // receiver cache costs more per cell than a second reservoir.
                if (diffuseGi && !oldGiReservoirs) cb.qualityFlags |= DisablePreparedReceivers;
                if (diffuseGi && !(cb.qualityFlags & DisablePreparedReceivers))
                {
                    if (!receivers && !receiverFailed)
                    {
                        try
                        {
                            const UINT bytes = ReceiverCells(texWidth,texHeight) * sizeof(PreparedReceiver);
                            receivers = MakeBuffer(bytes);
                            log("DXR prepared receivers %.1f MiB", double(bytes)/1048576.0);
                        }
                        catch (const std::exception& ex)
                        {
                            receiverFailed = true;
                            log("DXR receiver fallback: %s", ex.what());
                        }
                    }
                    if (!receivers) cb.qualityFlags |= DisablePreparedReceivers;
                }
                if (cb.qualityFlags != lastQualityFlags || useMaterials != lastReceiverMaterials)
                    cb.flags &= ~F::HistoryValid;
                if (!inputs.glassColor) cb.flags &= ~F::HasGlassSceneColor;
                cb.cacheEpoch = LightingEpoch(*frame, cb.flags, cb.qualityFlags, inputs.quarticLights);
                const bool stableLighting = reuse && cb.cacheEpoch == lastLightingEpoch;
                if (stableLighting) cb.flags |= 1u << 31;
                if (!inputs.diffuse) cb.flags &= ~Protocol::ReflectionFlags::HasDiffuse;
                if (scene.HasEmissive())
                {
                    cb.flags |= Protocol::ReflectionFlags::HasEmissive;
                    std::memcpy(cb.emission, scene.Emission(), sizeof(cb.emission));
                }
                // A configured emissive pass may have no sources in this scene.
                const bool useShortHistory = surfaceLighting && UsesIndirectLighting(cb.flags,frame->Fx.Areas) &&
                    previousLighting && PrepareShortLightingHistory(log);
                const auto sampling = cb.flags & (Protocol::ReflectionFlags::Adaptive | Protocol::ReflectionFlags::RoughRays |
                    Protocol::ReflectionFlags::FastChecker | Protocol::ReflectionFlags::Tiles | Protocol::ReflectionFlags::Budget |
                    Protocol::ReflectionFlags::Reflections | Protocol::ReflectionFlags::Lighting |
                    Protocol::ReflectionFlags::ScreenAO | Protocol::ReflectionFlags::ScreenGI | F::Reservoirs | F::Probes | F::Fog |
                    F::HasDiffuse);
                // A host fallback only changes the residual AO / GI contribution.
                // Preserve unrelated reflection, fog and shadow histories.
                const ScreenGiCoverage screenGi{cb.gridOrigin[3], cb.screenGIRange, cb.screenGIRayLength};
                extras.changedCoverage = ChangedCoverage(sampling, lastSampling, screenGi, lastScreenGi);
                const auto reuseHistory = PlanLightingHistory(cb.flags, hasHistory && consecutive,
                    sameRaster, sampling ^ lastSampling);
                if (!reuseHistory.pixels) cb.flags &= ~F::HistoryValid;
                // Each GI reservoir holds the residual after screen coverage.
                // Rebuild it on handover without dropping unrelated histories.
                cb.giMode = DiffuseHistoryMode(diffuseGi, lastGi && (cb.flags & F::HistoryValid),
                    extras.changedCoverage, oldGiReservoirs.Get() != nullptr);
                // Temporal and Filter reuse the ray metadata UAV for motion.
                // On cuts and in diagnostic views there is no useful motion to export.
                if (!targets.exportReflectionMotion || frame->Fx.Debug || !(cb.flags & F::HistoryValid))
                    cb.flags &= ~F::EnhancedInputs;
                if (tiled && surfaceLighting && (cb.flags & F::Adaptive) && (cb.flags & F::Emissive) &&
                    (cb.flags & F::HasEmissive) && !frame->Fx.Debug)
                    extras.guideFeedback = lastFeedback && (cb.flags & F::HistoryValid) &&
                        travel < 1.f && alignment > 0.995f ? 2u : 1u;
                // The depth guide is local, but only the host knows whether
                // the colour target still contains the matching frame.
                // A roughness change only invalidates the pane prefilter.
                cb.glassRoughness = frame->GlassRoughness;
                if (storeGlass && previousGlass && cb.glassRoughness == lastGlassRoughness &&
                    stableLighting && (cb.flags & F::HistoryValid) && !resetCache)
                    cb.flags |= ReuseGlass;
                if (!inputs.ssr)
                    cb.flags &= ~Protocol::ReflectionFlags::HasSsrMask;
                cb.storefrontRange = Protocol::StorefrontRange;
                cb.nightEmission = frame->NightEmission;
                cb.emissionBandCount = (std::min)(frame->EmissionBandCount,Protocol::MaxEmissionBands);
                // Conservative XY bounds. The shader still tests the exact sphere and spot cone.
                for (int axis = 0; axis < 2; ++axis)
                    cb.gridOrigin[axis] = std::floor(cb.eyePosition[axis] / 24.0f) * 24.0f - 192.0f;
                const bool simulateWaves = cb.waterFlags != 0;
                if (simulateWaves)
                {
                    const auto update = wakeClock.Advance(frame->WaterTimeMs,keepWakes && travel < 64.f);
                    if (previousWater && !update.reset && (cb.flags & F::HistoryValid) && alignment > 0.8f &&
                        lastTiledWater == tiledWater &&
                        lastWater == cb.waterFlags && lastWaterIntensity == cb.waterIntensity)
                        cb.waterHistory |= ReuseWaterHistory;
                    cb.rippleCount = ripples.Prepare(scene, cb.eyePosition, cb.gridOrigin, frame->WaterTimeMs,
                        update, frame->Fx);
                }
                const bool hashLighting = NeedsLightingKeys(cb.flags,traceGlass && reuse,cb.waterFlags,cb.waterIntensity);
                if (lighting && (cb.flags & F::Emissive))
                {
                    for (unsigned j = 0; j < Protocol::MaxWindows; ++j)
                    {
                        const auto& w = frame->Windows[j];
                        if (!w.TextureSlot) break;
                        // Native fill lights store the original window index.
                        if (!scene.HasTexture(w.TextureSlot)) continue;
                        cb.windows[j] = w;
                        const uint32_t windowKey = hashLighting ? WindowCellKey(w) : 0u;
                        auto edge = [&](int axis, float sign) {
                            const float radius = std::abs(w.Axis[axis]) + 8.0f;
                            return int(std::floor((w.Center[axis] + sign*radius - cb.gridOrigin[axis]) / 24.0f));
                        };
                        for (int y = (std::max)(0, edge(1,-1)); y <= (std::min)(15, edge(1,1)); ++y)
                            for (int x = (std::max)(0, edge(0,-1)); x <= (std::min)(15, edge(0,1)); ++x)
                            {
                                cb.windowMasks[y*16+x] |= 1u << j;
                                cb.cellKeys[y*16+x] += windowKey;
                            }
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
                    nee.Prepare(scene, cb.gridOrigin, cb.eyePosition[2], signGain);
                    rankedSigns.clear();
                    for (size_t j = 0; j < signs.size(); ++j)
                    {
                        const auto& b = signs[j];
                        const float gain = signGain(b);
                        if (!(gain > 0)) continue;
                        float d2 = 0;
                        for (int a = 0; a < 3; ++a)
                        {
                            const float d = b.center[a] - cb.eyePosition[a];
                            d2 += d*d;
                        }
                        if (d2 < 125.0f * 125.0f)
                            rankedSigns.emplace_back(-(std::min)(gain, 8.0f) * b.radius*b.radius / (1.0f + d2), j);
                        if (!hashLighting || !b.draw || b.draw > Protocol::MaxEmissiveDraws) continue;
                        // Age cached indirect light locally as an animated atlas changes frames.
                        uint32_t phase = 0;
                        if (cb.emission[b.draw - 1].Active)
                        {
                            phase = b.texture;
                            const auto& draw = cb.emission[b.draw - 1];
                            auto hash = [&](float f) {
                                phase = RenderScene::MixSceneWord(phase,std::bit_cast<uint32_t>(f));
                            };
                            for (float f : draw.U) hash(f);
                            for (float f : draw.V) hash(f);
                            hash(draw.Strength);
                        }
                        if (phase)
                        {
                            VisitEmitterCells<16,24>(b.center,cb.gridOrigin,b.radius,
                                [&](int cell, float) { cb.cellKeys[cell] += phase; });
                        }
                    }
                    // Preserve surface emission. Bound only explicit proposals,
                    // separately from the analytic local-light array.
                    const auto count = (std::min)(std::size(cb.signCenters), rankedSigns.size());
                    std::partial_sort(rankedSigns.begin(), rankedSigns.begin()+count, rankedSigns.end());
                    for (size_t j = 0; j < count; ++j)
                    {
                        const auto& b = signs[rankedSigns[j].second];
                        std::memcpy(cb.signCenters[j], b.center, sizeof(b.center));
                        std::memcpy(cb.signExtents[j], b.extent, sizeof(b.extent));
                        cb.signCenters[j][3] = b.radius;
                        cb.signExtents[j][3] = (std::min)(8.0f, signGain(b));
                        VisitEmitterCells<16,24>(b.center,cb.gridOrigin,b.radius,
                            [&](int cell, float) { cb.signMasks[cell] |= 1u << j; });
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
                FogDepthMasks depthMasks{};
                fog.instances = scene.PlacedInstances();
                const bool maskFogLights = (cb.flags & F::Fog) && !(disabled & Protocol::PerfDisable::FogLights);
                fog.slices = FogSliceCount(cb.budgetPressure);
                fog.anyLamp = !maskFogLights && cb.lightCount != 0;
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
                // Mirrors and both probe readers need the previous eye even without fog.
                std::memcpy(fog.previousEye, previousEye, sizeof(fog.previousEye));
                if (fog.cache && reuseHistory.fixedGrids && lastFogSlices > 0.f)
                    fog.previousSlices = lastFogSlices;
                const auto finishFog = [&]
                {
                    if (fog.cache) fogCells.Swap(oldFogCells);
                    lastFogSlices = fog.cache ? float(fog.slices) : 0.f;
                };
                LightCellWords cellWords{};
                uint32_t lampCount = 0;
                for (uint32_t i = 0; i < cb.lightCount; ++i)
                {
                    const auto& l = frame->Lights[i];
                    const LightBounds bounds(l, !(cb.qualityFlags & DisableClusterCulling), inputs.quarticLights);
                    uint32_t fogSlabs = 0;
                    const bool fogLamp = maskFogLights && !(l.Flags & Protocol::LightFlags::Fill);
                    if (fogLamp)
                    {
                        fog.anyLamp = 1;
                        depthMasks.Add(i,l,bounds,cb.eyePosition,fog.slices);
                        const auto bit = 1u << (i % 32);
                        fog.height[8][i / 32] |= bit;
                        // Widen each 12 m slab at its boundaries. Preserve the
                        // shader's exact sphere and spot tests for candidates.
                        const float z = l.Position[2] - cb.eyePosition[2];
                        // The paired headlamp offsets are horizontal. Both
                        // apertures use the same spot falloff in height.
                        for (unsigned h = 0; h < 8; ++h)
                            if (std::abs(z - (12.f * h - 42.f)) <= bounds.reach + 6.05f)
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
                    const float radius = bounds.Horizontal();
                    const int x0 = (std::max)(0, cell(l, 0, -radius)), x1 = (std::min)(15, cell(l, 0, radius));
                    const int y0 = (std::max)(0, cell(l, 1, -radius)), y1 = (std::min)(15, cell(l, 1, radius));
                    if (x1 < x0 || y1 < y0) continue;
                    const float cx = l.Position[0] - cb.gridOrigin[0] - 12.f;
                    const float cy = l.Position[1] - cb.gridOrigin[1] - 12.f;
                    const uint32_t lightKey = hashLighting ? LightCellKey(l) : 0u;
                    for (int y = y0; y <= y1; ++y)
                        for (int x = x0; x <= x1; ++x)
                        {
                            if (!bounds.TouchesCell(cx - 24.f*x, cy - 24.f*y)) continue;
                            const int index = y * 16 + x;
                            cb.masks[index][i / 32] |= 1u << (i % 32);
                            cellWords.Add(index,i);
                            // Out-of-slab lamps still feed the ninth fog mask.
                            if (fogLamp) fog.words.Add(index,i);
                            cb.windowMasks[index] |= fogSlabs;
                            if (l.Flags & Protocol::LightFlags::Emergency)
                                cb.windowMasks[index] |= 1u << (16u + i / 32u);
                            cb.cellKeys[index] += lightKey;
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
                // b0 fills 64 KiB. Reserve the top bit for one-frame reuse,
                // comparing the full hashes before packing the shader keys.
                const uint32_t receiverGuides = (inputs.motion ? HasReceiverMotion : 0u) |
                    (inputs.partialMotion ? PartialReceiverMotion : 0u) | (inputs.material ? HasMaterialGuide : 0u);
                const bool trackCells = useShortHistory && reuse && (cb.flags & F::DiffuseGI)
                    && CanReuseReceiverLighting(receiverGuides) && !(cb.qualityFlags & DisableLightingReuse);
                auto* frameBytes = static_cast<uint8_t*>(mappedConstants) + slot * ConstantStride;
                if (hashLighting)
                {
                    uint32_t movingKeys[256]{};
                    const auto& fixed = scene.StaticKeys(cb.gridOrigin,(cb.flags & F::Probes) != 0);
                    if (cb.flags & F::Probes)
                        std::memcpy(frameBytes + GeometryOffset,fixed.geometry,sizeof(fixed.geometry));
                    scene.HashCasters(cb.gridOrigin,movingKeys,nullptr,false);
                    const bool compareCells = trackCells && haveCellKeys && !resetCache && (cb.flags & F::HistoryValid)
                        && stableLighting && !std::memcmp(lastGridXY, cb.gridOrigin, sizeof(lastGridXY));
                    for (unsigned i = 0; i < 256; ++i)
                    {
                        const uint32_t key = cb.cellKeys[i] ^ (fixed.lighting[i] * 0x85ebca6bu) ^ (movingKeys[i] * 0x9e3779b9u);
                        const bool stable = compareCells && key == lastCellKeys[i];
                        if (trackCells) lastCellKeys[i] = key;
                        cb.cellKeys[i] = (key & 0x7fffffffu) | (stable ? 0x80000000u : 0u);
                    }
                    if (trackCells) std::memcpy(lastGridXY, cb.gridOrigin, sizeof(lastGridXY));
                }
                haveCellKeys = false;
                if (cb.lightCount)
                    std::memcpy(cb.lights, frame->Lights, cb.lightCount * sizeof(Protocol::Light));
                const auto plannedShadows = SurfaceShadowPasses(cb.flags, cb.sunIntensity, localWork.dispatch);
                auto surfaceOptions = surfaceLighting ? SurfaceFrameOptions(cb.flags, frame->Fx.Areas,
                    cb.sunIntensity, plannedShadows, cb.flashWords, lastSurface && (cb.flags & F::HistoryValid)) : 0u;
                const bool shadeSurface = (surfaceOptions & HasSurfaceDispatch) != 0u;
                // NRD REBLUR natively reconstructs checkerboard diffuse inputs; keep it active
                // regardless of the reflection FastChecker menu setting unless sparse sampling is disabled.
                const bool nrdCheckerboard = !(cb.qualityFlags & DisableSparseSampling);
                const bool denoiseSun = (plannedShadows & SunShadowPass) != 0u;
                const bool denoiseGi = nrdDiffuse.Prepare(diffuseGi && shadeSurface && (frame->Flags & F::NrdDiffuse),
                    nrdCheckerboard,denoiseSun,device,slot,*frame,width,height,texWidth,texHeight,
                    resetCache || !sameRaster || !(cb.flags & F::HistoryValid) || (extras.changedCoverage & F::ScreenGI),
                    [&](UINT w, UINT h, DXGI_FORMAT fmt) { return CreateUavTexture(w,h,fmt); },log);
                // The built-in histories exclude the bounce while NRD is active.
                if (denoiseGi != lastNrd) surfaceOptions &= ~HasSurfaceHistory;
                if (denoiseGi)
                {
                    surfaceOptions |= DenoiseDiffuseGi | (nrdCheckerboard ? NrdCheckerboard : 0u) |
                        (denoiseSun ? DenoiseSunShadow : 0u);
                    // REBLUR handles diffuse GI spatiotemporal accumulation; skip ReSTIR GI
                    // reservoir resampling, validation rays and history buffer swaps.
                    cb.giMode = RasterGiHitsOnly;
                    if (psoNrdShade) surfacePipeline = psoNrdShade.Get();
                }
                const auto shadowPasses = shadeSurface ? plannedShadows : 0u;
                if (shadowPasses && !(disabled & Protocol::PerfDisable::Blockers) && !blockers && !blockersFailed)
                {
                    try { blockers = CreateUavTexture(((texWidth+1)/2)*2, (texHeight+1)/2, DXGI_FORMAT_R32_UINT); }
                    catch (const std::exception& ex)
                    {
                        blockersFailed = true;
                        log("DXR opaque blocker cache unavailable: %s", ex.what());
                    }
                }
                // Keep the requested sampling mode stable across changes in lamp count.
                // Only the local reservoir loses its history after a skipped dispatch.
                const bool useReservoirs = (shadowPasses & LocalShadowPass) && localWork.reservoirs && (cb.flags & F::Reservoirs);
                if (!useReservoirs) cb.flags &= ~F::Reservoirs;
                const bool reuseReservoirs = useReservoirs && lastLocalReservoirs && (cb.flags & F::HistoryValid);
                // Both reservoirs refer to the same previous frame's lamp ranking.
                const bool trackLights = useReservoirs || fog.cache;
                if (!trackLights || (!fog.previousSlices && !(cb.flags & F::HistoryValid))) lightHistory.Reset();
                if (trackLights) lightHistory.Prepare(cb.lights, cb.lightCount, cb.previousToCurrent);
                // A texture refresh can flush radiance while leaving history valid.
                // ProbeTag rejects affected cells in both the readers and the update.
                cb.probeHistory = lighting && probeReady && (cb.flags & F::Probes) && reuseHistory.fixedGrids;
                std::memcpy(frameBytes,&cb,sizeof(cb));
                const bool fullNeeUpload = (disabled & Protocol::PerfDisable::NeeUploads) != 0;
                if (fullNeeUpload || uploadedNeeVersion[slot] != nee.DataVersion())
                {
                    std::memcpy(frameBytes + NeeOffset, &nee.data, sizeof(nee.data));
                    const size_t bytes = fullNeeUpload ? sizeof(nee.triangles) : nee.TriangleBytes();
                    if (mappedNeeTriangles && bytes)
                        std::memcpy(static_cast<uint8_t*>(mappedNeeTriangles) + slot * sizeof(nee.triangles), nee.triangles, bytes);
                    uploadedNeeVersion[slot] = nee.DataVersion();
                }

                const bool spray = simulateWaves && ripples.PrepareDetails(cb.eyePosition, cb.worldToClip, frame->Fx.WaterWind);
                if (spray)
                    std::memcpy(frameBytes + SprayOffset, ripples.sprayDrops, cb.rippleCount * sizeof(SprayCluster::Drops));
                if (simulateWaves)
                    ripples.UploadDetails(frameBytes + DetailsOffset,spray);
                std::memcpy(static_cast<uint8_t*>(mappedConstants) + slot * ConstantStride + SceneExtrasOffset, &extras, sizeof(extras));
                std::memcpy(static_cast<uint8_t*>(mappedConstants) + slot * ConstantStride + MaterialsOffset,
                    &frame->Materials, sizeof(frame->Materials));
                std::memcpy(static_cast<uint8_t*>(mappedConstants) + slot * ConstantStride + ReflectorOffset,
                    mirrorTiles.data(),sizeof(mirrorTiles));
                std::memcpy(static_cast<uint8_t*>(mappedConstants) + slot * ConstantStride + SecondaryDistantOffset,
                    frame->SecondaryDistant,sizeof(frame->SecondaryDistant));
                if (frame->Fx.Particles)
                {
                    uint32_t count;
                    const auto* draws = scene.Billboards(count);
                    SpriteTexture textures[Protocol::ReflectionSprites::MaxLocal];
                    const uint32_t active = (std::min)(frame->Fx.Particles,uint32_t(Protocol::ReflectionSprites::MaxLocal));
                    for (uint32_t i=0; i<active; ++i)
                        textures[i] = SpriteTexture::Resolve(frame->Fx.ParticleShape[i][3],draws,count,
                            [&](uint32_t id) { return scene.HasTexture(id); });
                    std::memcpy(frameBytes + SpriteTextureOffset,textures,active * sizeof(SpriteTexture));
                }
                if (SpriteGroups::Enabled(frame->Fx))
                {
                    const auto groups = SpriteGroups::Build(frame->Fx);
                    std::memcpy(static_cast<uint8_t*>(mappedConstants) + slot * ConstantStride + SpriteGroupsOffset,
                        &groups,sizeof(groups));
                }
                if (cb.rippleCount)
                    std::memcpy(static_cast<uint8_t*>(mappedConstants) + slot * ConstantStride + RippleOffset, &ripples.data, sizeof(ripples.data));
                ShadowLightMasks shadowMasks{};
                const auto* shadowCells = (shadowPasses & LocalShadowPass) ? cb.masks : nullptr;
                const bool useTree = cb.lightCount >= 64;
                if (useTree)
                {
                    LightTree tree{};
                    tree.Build(cb.lights,cb.lightCount,cb.masks);
                    shadowMasks.Build(cb.lights, cb.lightCount, tree.ids, shadowCells);
                    std::memcpy(static_cast<uint8_t*>(mappedConstants) + slot * ConstantStride + TreeOffset, &tree, sizeof(tree));
                }
                else
                    shadowMasks.Build(cb.lights, cb.lightCount, nullptr, shadowCells);
                std::memcpy(static_cast<uint8_t*>(mappedConstants) + slot * ConstantStride + ShadowMasksOffset,
                    &shadowMasks, sizeof(shadowMasks));
                float waterBounce[4]{};
                if (cb.waterFlags & Protocol::WaterFlags::Caustics)
                {
                    const float height = scene.WaterEyeHeight(), z = cb.sunDirection[2];
                    if (WaterBounceRange(height, z, cb.sunIntensity) && std::isfinite(cb.sunIntensity) &&
                        std::isfinite(cb.sunDirection[0]) && std::isfinite(cb.sunDirection[1]))
                    {
                        waterBounce[0] = WaterSourceOffset(cb.sunDirection[0], z);
                        waterBounce[1] = WaterSourceOffset(cb.sunDirection[1], z);
                        waterBounce[2] = height;
                        waterBounce[3] = cb.sunIntensity * WaterFresnel(z) * z * std::clamp((z - 0.16f) * 5.f, 0.f, 1.f);
                    }
                }
                std::memcpy(frameBytes + WaterBounceOffset, waterBounce, sizeof(waterBounce));
                std::memcpy(frameBytes + VerticalFinishOffset, inputs.verticalFinish.data(), 4 * sizeof(float));
                const bool layers = lighting && hasMirrors;
                if (layers && !layerHistory && !layerHistoryFailed)
                {
                    try
                    {
                        layerHistory = MakeBuffer(2ull * MirrorSlots * MirrorStride);
                    }
                    catch (const std::exception& e)
                    {
                        layerHistoryFailed = true;
                        log("DXR reflection layer history unavailable: %s",e.what());
                    }
                }
                if (shadowPasses & LocalShadowPass) PrepareStorefrontEmission(cb, log);
                const bool reuseEnvironment = Protocol::ScreenGuides::CanReuseEnvironmentHits(
                    cb.flags, inputs.material != nullptr, frame->Fx.Debug, cb.eyePosition, cb.environment);
                const uint32_t options[4] = { reflections && mirrorLayer ? 1u : 0u,
                    ShortLightingMode(useShortHistory,lastShortHistory && (surfaceOptions & HasSurfaceHistory)),
                    useTree ? 1u : 0u,
                    (spray ? HasSpray : 0u) | (layers && layerHistory ? HasLayerHistory : 0u) |
                    (hasMedia ? HasMedia : 0u) | (hasMirrors ? HasMirrors : 0u) |
                    (scene.HasLodTransitions() ? HasLodTransitions : 0u) | (useMaterials ? HasReceiverMaterials : 0u) |
                    (glossyRows && StoresGiReservoirs(cb.giMode) ? SeparateGlossyGi : 0u) |
                    (scene.HasCurrentMotion(cb.frame) ? HasCurrentSceneMotion : 0u) |
                    receiverGuides | (storefrontEmission ? HasStorefrontEmission : 0u) |
                    (reuseReservoirs ? HasLocalShadowHistory : 0u) | surfaceOptions |
                    (reuseEnvironment ? HasEnvironmentHistory : 0u) | (storeGlass ? StoreGlassDistance : 0u) |
                    (inputs.quarticLights ? QuarticLights : 0u) |
                    (targets.additiveSky && !frame->Fx.Debug && !(cb.qualityFlags & DisablePaintGlassSky) ? AdditiveSkyOutput : 0u) |
                    (captureLenses ? CaptureLensReport : 0u) | shadowPasses };
                std::memcpy(static_cast<uint8_t*>(mappedConstants) + slot * ConstantStride + OptionsOffset, options, sizeof(options));
                auto* effects = static_cast<uint8_t*>(mappedConstants) + slot * ConstantStride + EffectsOffset;
                std::memcpy(effects, &frame->Fx, sizeof(frame->Fx));
                if (simulateWaves)
                    ripples.UploadSurface(effects + sizeof(frame->Fx));
                DxrScene::Scene::VisibilityGrid visibility;
                if (disabled & Protocol::PerfDisable::EmptySegments)
                {
                    visibility = {};
                    visibility.uncertain = 7u;
                }
                else scene.FillVisibility(visibility, cb.eyePosition);
                std::memcpy(static_cast<uint8_t*>(mappedConstants) + slot * ConstantStride + VisibilityOffset, &visibility, DxrScene::Scene::VisibilityBytes);
                std::memcpy(frameBytes + CellWordsOffset, &cellWords, sizeof(cellWords));
                if (maskFogLights) std::memcpy(frameBytes + FogDepthOffset,&depthMasks,sizeof(depthMasks));
                std::memcpy(frameBytes + FogOffset, &fog, sizeof(fog));
                EmissionHistory changes{};
                MapEmitters(cb, lampCount, changes);
                const bool sunGrid = (shadowPasses & SunShadowPass) && blockers &&
                    !(cb.qualityFlags & DisableWorldBlockers) && !(disabled & Protocol::PerfDisable::Blockers);
                // Each resolution has ten words per cluster plus a header.
                // Only the outer level owns the separate four-word sun hints.
                const UINT lightGridSlices = (disabled & Protocol::PerfDisable::SparseLights) ? 64u :
                    (cb.lightCount >= 16u ? 16u : 8u);
                GridWork gridWork = GridWork::Off;
                uint64_t curLightGridHash = 0;
                if (!gridFailed &&
                    (sunGrid || (cb.lightCount >= 8 && (reflections || (cb.flags & F::DiffuseGI)))) &&
                    !(disabled & Protocol::PerfDisable::LightGrid))
                {
                    try
                    {
                        if (Pipeline(psoBuildGrid, log, "BuildLightGrid", DxrBuildLightGridShader))
                        {
                            if (!lightGrid) lightGrid = MakeBuffer(32 * 32 * 8 * (2 * 11 + 4) * sizeof(uint32_t));
                            // State 1 clears the two hint words. State 2 keeps only
                            // triangle candidates, never a previous visibility result.
                            const bool retain = gridReady && reuseHistory.fixedGrids &&
                                !(disabled & Protocol::PerfDisable::Blockers) &&
                                gridAnchor[0] == cb.gridOrigin[0] && gridAnchor[1] == cb.gridOrigin[1] &&
                                std::abs(gridAnchor[2] - cb.eyePosition[2]) < 4.f;
                            if (scene.PlacedInstances())
                            {
                                changes.gridState = retain ? 2u : 1u;
                                curLightGridHash = LightGridKey(cb.lights,cb.lightCount,cb.qualityFlags,disabled,useTree,
                                    inputs.quarticLights);
                                // Hints tolerate vertical shifts across bands. Masks require
                                // the exact height used by both cluster resolutions.
                                gridWork = PlanLightGrid(retain,lastLightGridHash,curLightGridHash,
                                    gridAnchor[2],cb.eyePosition[2]);
                            }
                        }
                    }
                    catch (const std::exception& ex)
                    {
                        gridFailed = true;
                        log("DXR keeping original light lists: %s", ex.what());
                    }
                }
                if (shadowPasses && blockers && !(disabled & Protocol::PerfDisable::Blockers))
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
                if (reuseEnvironment)
                {
                    TrafficHeights heights;
                    scene.MovingHeights(cb.eyePosition,heights);
                    std::memcpy(static_cast<uint8_t*>(mappedConstants) + slot * ConstantStride + TrafficOffset, heights, sizeof(heights));
                }
                if (cb.tickers.Count || (visibility.uncertain & (256u << 2)))
                {
                    // b2 is full. XYZ hold ticker masks, W holds independent
                    // decal columns in visibility grid coordinates.
                    static_assert(Protocol::MaxTickerRuns <= 96);
                    TickerCells cells{};
                    for (unsigned i = 0; i < 256; ++i) cells[i][3] = visibility.columns[2][i];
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
                WriteDescriptors(scene,inputs,targets,cb.flags,traceGlass);
                if (glass && !traceGlass) ClearOutput(cmd, glass, 7);
                const auto address = constantBuffer->GetGPUVirtualAddress() + slot * ConstantStride;
                auto bind = [&](ID3D12GraphicsCommandList* target)
                {
                    target->SetDescriptorHeaps(1, heaps);
                    target->SetComputeRootSignature(rootSig.Get());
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
                    if (ReusesLightGrid(gridWork)) return;
                    gridAnchor[0] = cb.gridOrigin[0];
                    gridAnchor[1] = cb.gridOrigin[1];
                    gridAnchor[2] = cb.eyePosition[2];
                };
                auto dispatchGrid = [&]
                {
                    if (!changes.gridState || ReusesLightGrid(gridWork)) return;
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
                auto& volume = volumeQueries[slot];
                volume.count = 0;
                auto startAsync = [&](auto prepareVolume)
                {
                    if (!asyncFog || profile || (disabled & Protocol::PerfDisable::AsyncFog) ||
                        !asyncFog->Prepare(device, slot)) return false;
                    auto* target = asyncFog->integrate.Get();
                    bind(target);
                    // Sample across the rotating update phases. Resolve on
                    // the owning queue before the existing completion signal.
                    const bool measure = queryHeap && asyncFog->ticksPerMs > 0.0 && cb.frame % 13u == 0;
                    const UINT base = VolumeQueryBase(slot);
                    const auto stamp = [&](UINT index)
                    {
                        target->EndQuery(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, base + index);
                    };
                    if (measure) stamp(0);
                    prepareVolume(target);
                    if (measure && (cb.flags & F::Probes)) stamp(volume.Append(0));
                    integrate(target);
                    if (measure)
                    {
                        if (cb.flags & F::Fog) stamp(volume.Append(1));
                        target->ResolveQueryData(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, base, volume.count + 1,
                            queryReadback.Get(), uint64_t(base) * sizeof(uint64_t));
                        volumeTicksPerMs[slot] = asyncFog->ticksPerMs;
                    }
                    if (SUCCEEDED(target->Close())) return true;
                    volume.count = 0;
                    asyncFog->tail->Close();
                    asyncFog->failed = true;
                    return false;
                };
                auto joinAsync = [&]
                {
                    Check(cmd->Close(), "DXR pre-resolve list");
                    asyncFog->pending = true;
                    cmd = asyncFog->tail.Get();
                    bind(cmd);
                };
                bind(cmd);

                const UINT gx = (width + 7) / 8;
                const UINT gy = (height + 7) / 8;

                const UINT qBase = slot * TimestampsPerFrame;
                auto& queries = timingQueries[slot];
                queries.count = 0;
                // The resolve tail may switch command lists, but stays on the direct queue.
                const auto mark = [&](UINT stage, bool active = true)
                {
                    if (!queryHeap || !active) return;
                    if (const UINT index = queries.Append(stage))
                        cmd->EndQuery(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qBase + index);
                };
                if (queryHeap)
                    cmd->EndQuery(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qBase);

                dispatchGrid();
                rememberGrid();
                if (tiled || profile || tiledWater || detectWater)
                {
                    UavBarriers(cmd, { workList.Get(), tiledWater ? waterDelta.Get() : nullptr });
                    cmd->SetPipelineState(resetTiles.Get());
                    cmd->Dispatch(1, 1, 1);
                    UavBarrier(cmd, workList.Get());
                }
                if (tiledWater || detectWater)
                {
                    cmd->SetPipelineState(classifyWater.Get());
                    cmd->Dispatch((width + 15) / 16, (height + 15) / 16, 1);
                }
                mark(0);
                // ClassifyWater and Classify write disjoint workList slots and separate
                // target textures, so they can overlap without a barrier between them.
                if (reflections || shadeSurface)
                {
                    cmd->SetPipelineState(classify.Get());
                    if (reflections) cmd->Dispatch(gx, gy, 1);
                    else cmd->Dispatch((width + 15) / 16, (height + 15) / 16, 1);
                }
                // Order classification writes before TileArgs and tracing/lighting passes.
                const auto& currentHistory = reflectionHistory[parity ^ 1u];
                ID3D12Resource* const surfaceBuffer = gbuffer ? gbuffer.Get() : lightingGbuffer.Get();
                UavBarriers(cmd, {
                    (tiled || profile || tiledWater || detectWater) ? workList.Get() : nullptr,
                    (reflections || shadeSurface) ? surfaceBuffer : nullptr,
                    ((reflections || shadeSurface) && receiverMaterials) ? receiverMaterials.Get() : nullptr,
                    reflections ? output : nullptr,
                    reflections ? reflectionGuide.Get() : nullptr,
                    reflections ? reflectionMotion.Get() : nullptr,
                    reflections ? currentHistory.color.Get() : nullptr,
                    reflections ? currentHistory.geometry.Get() : nullptr,
                    reflections ? mirrorLayer.Get() : nullptr,
                    (tiledWater || detectWater) ? waterDelta.Get() : nullptr,
                    (tiledWater || detectWater) ? waterNormals.Get() : nullptr
                });
                mark(1);
                if (tiled || tiledWater)
                {
                    cmd->SetPipelineState(tileArgs.Get());
                    cmd->Dispatch(1, 1, 1);
                    BufferUse(cmd, dispatchArgs.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, false);
                }
                auto dispatch = [&](ID3D12PipelineState* pipeline, std::initializer_list<ID3D12Resource*> barriers)
                {
                    if (!reflections) return;
                    cmd->SetPipelineState(pipeline);
                    if (tiled) cmd->ExecuteIndirect(indirect.Get(), 1, dispatchArgs.Get(), 0, nullptr, 0);
                    else cmd->Dispatch(gx, gy, 1);
                    UavBarriers(cmd, barriers);
                };
                const bool sorted = trace && trace == psoSorted.Get();
                dispatch(trace, { output, reflectionGuide.Get(), reflectionMotion.Get(),
                    currentHistory.geometry.Get(), mirrorLayer.Get() });
                mark(2, reflections || tiledWater);

                dispatch(psoFill.Get(), { output, reflectionGuide.Get(),
                    currentHistory.geometry.Get(), mirrorLayer.Get() });
                mark(3, reflections);

                dispatch(psoTemporal.Get(), { currentHistory.color.Get(),
                    currentHistory.geometry.Get(), reflectionMotion.Get() });
                mark(4, reflections);

                // Lighting also reads reflection guides. Emit targeted UAV barriers
                // rather than a global flush so independent passes can overlap.
                dispatch(psoFilter.Get(), { output, reflectionMotion.Get() });
                if (reflections && lighting)
                    UavBarriers(cmd, { reflectionGuide.Get(), reflectionMotion.Get(), radianceCache.Get(), lightGrid.Get() });
                if (tiled && !tiledWater) BufferUse(cmd, dispatchArgs.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, true);
                mark(5, reflections);

                if (traceGlass)
                {
                    cmd->SetPipelineState(psoGlass.Get());
                    cmd->Dispatch(((std::max)(width / 2, 1u) + 7) / 8, ((std::max)(height / 2, 1u) + 7) / 8, 1);
                    UavBarriers(cmd, { targets.glass, glassHitDistance.Get(), radianceCache.Get(), lightGrid.Get() });
                }
                mark(6, traceGlass);
                if (lighting)
                {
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
                    mark(7, !overlap && (cb.flags & F::Probes));
                    if (!overlap) integrate(cmd);
                    mark(8, !overlap && (cb.flags & F::Fog));
                    if (diffuseGi)
                    {
                        cmd->SetPipelineState(psoDiffuseHits.Get());
                        cmd->Dispatch((width + 31) / 32, (height + 15) / 16, 1);
                        UavBarriers(cmd, { giReservoirs.Get(),
                            !(cb.qualityFlags & DisablePreparedReceivers) ? receivers.Get() : nullptr });
                    }
                    mark(9, diffuseGi);
                    // The local pass consumes the sun sampler state and preserves
                    // the sun bits in the shared blocker word. The last pass reads
                    // both results before updating the temporal history.
                    const auto dispatchSurface = [&](ID3D12PipelineState* pipeline,
                        std::initializer_list<ID3D12Resource*> outputs)
                    {
                        cmd->SetPipelineState(pipeline);
                        cmd->Dispatch((width + 15) / 16, (height + 15) / 16, 1);
                        UavBarriers(cmd, outputs);
                    };
                    if (shadowPasses & SunShadowPass)
                        dispatchSurface(psoSunShadows.Get(), { sunLighting.Get(), blockers.Get(), lightGrid.Get() });
                    mark(10, (shadowPasses & SunShadowPass) != 0);
                    if (shadowPasses & LocalShadowPass)
                        dispatchSurface(psoLocalShadows.Get(),
                            { localLighting.Get(), storefrontEmission.Get(), blockers.Get(), lightGrid.Get(), reservoirs.Get() });
                    mark(11, (shadowPasses & LocalShadowPass) != 0);
                    blockersValid = changes.blockerCount != 0;
                    if (shadeSurface)
                        dispatchSurface(surfacePipeline,
                            { lightingDelta.Get(), lightingSurface.Get(), fastLighting.Get(), reservoirs.Get(), giReservoirs.Get() });
                    mark(12, shadeSurface);
                    if (denoiseGi)
                    {
                        nrdDiffuse.Record(cmd,slot);
                        bind(cmd);
                        mark(NrdStage);
                    }
                    if (traceWater)
                    {
                        cmd->SetPipelineState(psoWater.Get());
                        if (tiledWater)
                        {
                            cmd->ExecuteIndirect(indirect.Get(), 1, dispatchArgs.Get(), sizeof(D3D12_DISPATCH_ARGUMENTS), nullptr, 0);
                            BufferUse(cmd, dispatchArgs.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, true);
                        }
                        else cmd->Dispatch((width + 15) / 16, (height + 15) / 16, 1);
                        UavBarriers(cmd, { waterDelta.Get(), waterNormals.Get() });
                    }
                    mark(13, traceWater);
                    if (overlap) joinAsync();
                    // The direct queue joins async integration before this transition.
                    if (cb.flags & F::Fog) RenderScene::DX12::TransitionCompute(cmd, true, froxels.Get());
                    if (layers && layerHistory) UavBarrier(cmd,layerHistory.Get());
                    mark(14);
                    cmd->SetPipelineState(psoResolve.Get());
                    cmd->Dispatch(gx, gy, 1);
                    if (shadeSurface && previousLighting && FiltersLightingOutliers(cb.flags, frame->Fx.Areas))
                        UavBarrier(cmd, previousLighting.Get());
                    mark(15);
                    litColor = nativeOutput ? nativeOutput : litComposite.Get();
                    RenderScene::DX12::TransitionCompute(cmd, {
                        {(cb.flags & F::Fog) ? froxels.Get() : nullptr,false},
                        {nativeOutput ? nullptr : litColor,true}
                    });
                    if (shadeSurface && previousLighting)
                    {
                        if (useShortHistory) fastLighting.Swap(oldFastLighting);
                        // GI resolve writes the cleaned centre directly to u13
                        // after the surface UAV barrier. Other modes keep
                        // the original ping-pong without a resolve write.
                        if (!FiltersLightingOutliers(cb.flags,frame->Fx.Areas))
                            lightingDelta.Swap(previousLighting);
                        lightingSurface.Swap(previousSurface);
                        if (useReservoirs) reservoirs.Swap(previousReservoirs);
                        if (StoresGiReservoirs(cb.giMode)) giReservoirs.Swap(oldGiReservoirs);
                    }
                    if (traceWater && previousWater)
                    {
                        waterDelta.Swap(previousWater);
                        waterNormals.Swap(previousWaterNormals);
                    }
                }
                const UINT asyncFlags = asyncFog && asyncFog->pending ? cb.flags & (F::Fog | F::Probes) : 0u;
                if (queryHeap)
                {
                    mark(16, lighting);
                    cmd->ResolveQueryData(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qBase, queries.count + 1,
                        queryReadback.Get(), uint64_t(qBase) * sizeof(uint64_t));
                    targetAtSubmit[slot] = pressure.targetMs;
                    pressureAtSubmit[slot] = cb.budgetPressure;
                    budgetGeneration[slot] = pressure.generation;
                    widthAtSubmit[slot] = width;
                    heightAtSubmit[slot] = height;
                    asyncAtSubmit[slot] = asyncFlags;
                    gridAtSubmit[slot] = gridWork;
                    giAtSubmit[slot] = {cb.frame, shadeSurface ? cb.flags : 0u, lastSurface ? lastSampling : 0u};
                }

                // Sample the existing indirect count after the last timestamp.
                // Full profiling already copies this word on every submission.
                const bool sampleWater = tiledWater && queryHeap && counters && (profile || cb.frame % 13u == 0u);
                waterSampleAtSubmit[slot] = sampleWater;
                if (profile || detectWater || sampleWater)
                {
                    BufferUse(cmd, workList.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, false);
                    lensReady[slot] = captureLenses;
                    if (captureLenses)
                    {
                        lensFrames[slot] = cb.frame;
                        lensRows[slot] = previousLenses;
                    }
                    // Discovery and timing only need the water count.
                    const UINT offset = profile ? 0u : WaterTileCountIndex * sizeof(uint32_t);
                    const UINT bytes = profile ? (captureLenses ? ReadbackBytes : EventBytes) : sizeof(uint32_t);
                    cmd->CopyBufferRegion(counters.Get(), slot * ReadbackBytes + offset, workList.Get(), offset, bytes);
                    BufferUse(cmd, workList.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, true);
                    counterReady[slot] = profile;
                    waterProbeReady[slot] = detectWater;
                }
                const UINT paths = (sorted ? 1u : 0u) | (changes.gridState ? 2u : 0u) |
                    (asyncFlags & F::Fog ? 4u : 0u) | (asyncFlags & F::Probes ? 8u : 0u);
                if (paths != lastPaths)
                {
                    lastPaths = paths;
                    log("DXR active paths: sorted hits %u, shared light grid %u, async fog %u, async probes %u",
                        paths & 1u, (paths >> 1u) & 1u, (paths >> 2u) & 1u, paths >> 3u);
                }
                probeReady = lighting && (cb.flags & F::Probes);
                if (probeReady) probes.Swap(nextProbes);
                finishFog();
                previousGlass = storeGlass;
                lastGlassRoughness = cb.glassRoughness;
                wroteReflection = reflections;
                wroteMotion = reflections && (cb.flags & F::EnhancedInputs);
                parity ^= 1u;
                hasHistory = true;
                lastGi = StoresGiReservoirs(cb.giMode);
                lastNrd = denoiseGi;
                lastSurface = shadeSurface && previousLighting;
                lastShortHistory = shadeSurface && useShortHistory;
                lastLocalReservoirs = useReservoirs;
                lastWater = cb.waterFlags;
                lastTiledWater = tiledWater;
                lastWaterIntensity = cb.waterIntensity;
                std::memcpy(previousEye, cb.eyePosition, sizeof(previousEye));
                std::memcpy(previousForward, cb.worldToClip[3], sizeof(previousForward));
                lastSampling = sampling;
                lastScreenGi = screenGi;
                previousLightingPressure = cb.budgetPressure;
                lastFeedback = extras.guideFeedback != 0;
                lastLightingEpoch = cb.cacheEpoch;
                haveCellKeys = trackCells;
                lastQualityFlags = cb.qualityFlags;
                lastReceiverMaterials = useMaterials;
                lensSample = lensView ? (lensSample + 1u) % 12u : 0u;
                lastDebugView = frame->Fx.Debug;
                lastFrame = frame->FrameIndex;
                sceneEpoch = frame->SceneEpoch;
                if ((reflections || surfaceLighting) && (!wantsSurface || lighting))
                {
                    auto recorded = scene.RecordedEffects(gpuUs, cb.flags, (shadowPasses & LocalShadowPass) != 0u);
                    recorded.rescaledHistory = reuseHistory.Rescaled();
                    if (pending) *pending = recorded;
                    else recorded.Publish();
                }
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
        // Consume the transport bit before reusing its position as FlagReuseGlass.
        static constexpr uint32_t ReuseGlass = Protocol::ReflectionFlags::NrdDiffuse;
        static_assert(ReuseGlass == (1u << 23));
        static constexpr UINT RadianceWidth = 2048;
        static constexpr UINT RadianceHeight = 1280; // final 256 rows hold surface samples
        static constexpr UINT SrvCount = 33;
        static constexpr UINT UavBase = SrvCount;
        static constexpr UINT UavCount = 49;
        static constexpr UINT BindlessBase = UavBase + UavCount;
        static constexpr UINT BindlessCount = Protocol::MaxBindlessTextures;
        static constexpr UINT RadianceCacheSlot = UavBase + 6;
        static constexpr UINT DescriptorCount = SrvCount + UavCount + BindlessCount;
        DxrScene::TextureDescriptorVersions uploadedBindless[FrameSlots];
        bool bindlessInitialized[FrameSlots]{};
        static constexpr UINT NrdStage = 17;
        static constexpr UINT TimestampsPerFrame = NrdStage + 2;
        static constexpr UINT VolumeQueryBase(UINT index) { return TimestampsPerFrame * FrameSlots + 3u * index; }
        static constexpr UINT64 NeeOffset = (sizeof(Constants) + 255) & ~UINT64(255);
        static constexpr UINT64 RippleOffset = NeeOffset + sizeof(NeeCache::Data);
        static constexpr UINT64 OptionsOffset = RippleOffset + sizeof(Ripples::Data);
        static_assert(OptionsOffset - NeeOffset == 21248); // NeeGuides up to passOptions
        static constexpr UINT64 TreeOffset = OptionsOffset + 16;
        static constexpr UINT64 DetailsOffset = TreeOffset + sizeof(LightTree);
        static constexpr UINT64 SceneExtrasOffset = DetailsOffset + sizeof(Ripples::Details);
        static_assert(SceneExtrasOffset + sizeof(SceneExtras) - NeeOffset == 28608);
        static constexpr UINT64 GeometryOffset = SceneExtrasOffset + sizeof(SceneExtras);
        static constexpr UINT64 MaterialsOffset = GeometryOffset + 1024;
        static_assert(MaterialsOffset - NeeOffset == 29632);
        static_assert(Protocol::MaxEmissionBands == 16 && Protocol::MaxNormalLayouts == 4);
        static constexpr UINT64 SpriteGroupsOffset = MaterialsOffset + sizeof(Protocol::MaterialInputs);
        static constexpr UINT64 ReflectorOffset = SpriteGroupsOffset + sizeof(SpriteGroups);
        using ReflectorTiles = RenderScene::ReflectorTiles;
        static constexpr UINT64 SecondaryDistantOffset = ReflectorOffset + sizeof(ReflectorTiles);
        static constexpr UINT MirrorStride = 24;
        static constexpr UINT64 ShadowMasksOffset = SecondaryDistantOffset + sizeof(Protocol::FrameData::SecondaryDistant);
        static constexpr UINT64 WaterBounceOffset = ShadowMasksOffset + sizeof(ShadowLightMasks);
        static constexpr UINT64 VerticalFinishOffset = WaterBounceOffset + 4 * sizeof(float);
        static constexpr UINT64 SprayOffset = VerticalFinishOffset + 4 * sizeof(float);
        static_assert(SprayOffset - NeeOffset == 30960);
        static constexpr UINT64 SpriteTextureOffset = SprayOffset + sizeof(Ripples::SprayTable);
        static_assert(SpriteTextureOffset - NeeOffset == 34032);
        static constexpr UINT64 CellWordsOffset = SpriteTextureOffset + Protocol::ReflectionSprites::MaxLocal * sizeof(SpriteTexture);
        static_assert(CellWordsOffset - NeeOffset == 35056);
        static constexpr UINT64 FogDepthOffset = CellWordsOffset + sizeof(LightCellWords);
        static_assert(FogDepthOffset - NeeOffset == 35312);
        static constexpr UINT64 GuideEnd = FogDepthOffset + sizeof(FogDepthMasks);
        static constexpr UINT64 EffectsOffset = (GuideEnd + 255) & ~UINT64(255);
        static_assert(SpriteGroupsOffset - NeeOffset == 30336);
        static_assert(ReflectorOffset - NeeOffset == 30528);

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
            uint32_t height[9][8];
            LightCellWords words;
            uint32_t instances, slices, anyLamp, cache;
            float previousEye[3], previousSlices;
            Protocol::FogCloudTile cloud;
        };
        static_assert(sizeof(FogGuides) == 656);
        static constexpr UINT64 FogOffset = VisibilityOffset + DxrScene::Scene::VisibilityBytes;
        static constexpr UINT64 ConstantStride = (FogOffset + sizeof(FogGuides) + 255) & ~UINT64(255);
        static_assert(ConstantStride - EffectsOffset <= 65536);
        static_assert(EffectsOffset - NeeOffset <= 65536);
        static_assert(ConstantStride % 256 == 0);

        PipelineCompiler compiler;
        Protocol::TraceStartup* traceStartup = nullptr;
        uint64_t adapterKey = 0, rootHash = 0;
        bool pipelinesPending = false;
        Protocol::TracePlan tracePlan;
        bool directTrace = false, coreReady = false, reflectionFiltersReady = false, wroteReflection = false;
        D3D12_PIPELINE_STATE_FLAGS pipelineFlags = D3D12_PIPELINE_STATE_FLAG_NONE;
        ID3D12Device5* device = nullptr;
        ComPtr<ID3D12RootSignature> rootSig;
        ComPtr<ID3D12PipelineState> resetTiles, classify, tileArgs;
        ComPtr<ID3D12CommandSignature> indirect;
        ComPtr<ID3D12Resource> workList, dispatchArgs, counters, gbuffer, lightingGbuffer;
        const uint32_t* mappedCounters = nullptr;
        bool counterReady[FrameSlots]{};
        LightHistory lightHistory;
        NeeCache nee;
        std::vector<std::pair<float, size_t>> rankedSigns;
        uint64_t uploadedNeeVersion[FrameSlots]{};
        RenderScene::WaterWakeClock wakeClock;
        Ripples ripples;
        static_assert(WaterTileCountIndex < EventCount);
        static constexpr UINT EventBytes = sizeof(uint32_t) * EventCount;
        static constexpr UINT ReadbackBytes = HeaderWords * sizeof(uint32_t);
        bool lensReady[FrameSlots]{};
        uint32_t lensFrames[FrameSlots]{};
        uint64_t events[EventCount]{};
        uint32_t profiles = 0, lastDisabled = ~0u;
        double gpuMs[300]{};
        RenderScene::RayPressure pressure{};
        float previousLightingPressure = 1.f;
        bool lastFeedback = false;
        ComPtr<ID3D12PipelineState> psoTrace, psoFill, psoTemporal, psoFilter, psoGlass, psoResolve;
        ComPtr<ID3D12PipelineState> psoSunShadows, psoLocalShadows;
        ComPtr<ID3D12PipelineState> psoDiffuseHits, psoShadeLighting, psoNrdShade, psoNoBounce;
        ComPtr<ID3D12PipelineState> psoSorted;
        bool gridFailed = false;
        UINT lastPaths = ~0u;
        bool giPipelineFailed = false;
        ComPtr<ID3D12DescriptorHeap> srvUavHeap, clearCpuHeap;
        ComPtr<ID3D12QueryHeap> queryHeap;
        ComPtr<ID3D12Resource> queryReadback;
        const uint64_t* mappedTicks = nullptr;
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
        float targetAtSubmit[FrameSlots]{}, pressureAtSubmit[FrameSlots]{};
        RenderScene::GpuBudgetWindow budgetWindow{};
        uint32_t budgetGeneration[FrameSlots]{};
        UINT widthAtSubmit[FrameSlots]{}, heightAtSubmit[FrameSlots]{};
        RenderScene::GpuStageQueries<TimestampsPerFrame - 1> timingQueries[FrameSlots]{};
        RenderScene::GpuStageQueries<2> volumeQueries[FrameSlots]{};
        double volumeTicksPerMs[FrameSlots]{};
        RenderScene::GpuStageAverages<2> volumeTimes{};
        UINT asyncAtSubmit[FrameSlots]{};
        UINT minWidth = 0, minHeight = 0, maxWidth = 0, maxHeight = 0;
        uint32_t asyncProbes = 0, asyncVolumes = 0;
        double timingSumsMs[TimestampsPerFrame - 1]{};
        GridWork gridAtSubmit[FrameSlots]{};
        GiCoverageStats::Sample giAtSubmit[FrameSlots]{};
        GiCoverageStats giStats{};
        bool waterSampleAtSubmit[FrameSlots]{};
        WaterTileStats waterStats{};
        LightGridStats gridStats{};
        uint32_t timingSamples = 0;

        ComPtr<ID3D12Resource> reflectionGuide, reflectionMotion, lightingDelta, litComposite;
        ComPtr<ID3D12Resource> mirrorLayer;
        struct ReflectionHistory
        {
            ComPtr<ID3D12Resource> color, geometry;
        };
        ReflectionHistory reflectionHistory[2];
        ComPtr<ID3D12Resource> radianceCache;

        UINT descriptorSize = 0;
        uint32_t texWidth = 0, texHeight = 0, activeWidth = 0, activeHeight = 0;
        ComPtr<ID3D12Resource> fastLighting, oldFastLighting, blockers;
        bool blockersValid = false, blockersFailed = false;
        ComPtr<ID3D12Resource> previousLighting, lightingSurface, previousSurface;
        ComPtr<ID3D12Resource> giReservoirs, oldGiReservoirs;
        ComPtr<ID3D12Resource> receivers, sunLighting, localLighting, storefrontEmission;
        bool storefrontEmissionFailed = false;
        bool receiverFailed = false;
        ComPtr<ID3D12Resource> receiverMaterials;
        bool materialsFailed = false, lastReceiverMaterials = false;
        bool giFailed = false, lastGi = false, glossyRows = false;
        ScreenGiCoverage lastScreenGi{};
        RenderScene::DX12::NrdDiffuse<FrameSlots> nrdDiffuse;
        bool lastNrd = false;
        UINT nrdSamples = 0;
        bool lastSurface = false, lastShortHistory = false, lastLocalReservoirs = false;
        ComPtr<ID3D12Resource> probes, nextProbes, froxels, reservoirs, previousReservoirs;
        bool probeReady = false;
        ComPtr<ID3D12Resource> fogCells, oldFogCells;
        bool fogCacheFailed = false, layerHistoryFailed = false;
        ComPtr<ID3D12Resource> layerHistory;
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
        bool waterFailed = false, lastTiledWater = false;
        uint32_t lastWater = 0;
        float lastWaterIntensity = 0.f;
        float previousEye[3]{}, previousForward[3]{};
        uint32_t unavailable = 0;
        ComPtr<ID3D12Resource> glassHitDistance;
        bool wroteMotion = false, previousGlass = false;
        float lastGlassRoughness = 0.f;
        uint32_t parity = 0;
        uint32_t sceneEpoch = 0;
        bool initialized = false;
        bool failed = false;
        bool hasHistory = false;
        uint32_t lastCellKeys[256]{};
        float lastGridXY[2]{};
        bool haveCellKeys = false;
        uint32_t lastFrame = 0, lastSampling = 0, lastLightingEpoch = 0, lastQualityFlags = 0;
        uint32_t lastDebugView = 0;
        bool lastEnvironment = false, reportedEnvironment = false;
        bool cacheCleared = false;
        bool glassFailed = false, glassHistoryFailed = false;
        bool lightingFailed = false, shortHistoryFailed = false;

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

        static void UavBarriers(ID3D12GraphicsCommandList* cmd, std::initializer_list<ID3D12Resource*> resources)
        {
            D3D12_RESOURCE_BARRIER list[12]{};
            UINT count = 0;
            for (ID3D12Resource* resource : resources)
            {
                if (!resource || count >= 12) continue;
                list[count].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                list[count].UAV.pResource = resource;
                ++count;
            }
            if (count) cmd->ResourceBarrier(count, list);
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
        bool Pipeline(ComPtr<ID3D12PipelineState>& target, LogFunction log, const char* stage, const unsigned char (&code)[N],
            Protocol::TraceStartup* startup = nullptr)
        {
            const bool ready = compiler.Poll(target, device, rootSig.Get(), adapterKey, rootHash, pipelineFlags, log, stage, code, startup);
            if (!ready) pipelinesPending = true;
            return ready;
        }

        void AllocateShadowBuffer(ComPtr<ID3D12Resource>& scratch, UINT stride, const char* name, LogFunction log)
        {
            const uint64_t bytes = uint64_t(ReceiverCells(texWidth,texHeight)) * stride;
            if (bytes > UINT32_MAX) throw std::runtime_error("direct lighting buffer too large");
            scratch = MakeBuffer(UINT(bytes));
            log("DXR %s buffer %.1f MiB", name, double(bytes)/1048576.0);
        }

        void PrepareStorefrontEmission(const Constants& cb, LogFunction log)
        {
            if (storefrontEmission || storefrontEmissionFailed ||
                !NeedsStorefrontEmission(cb.flags, cb.lights, cb.lightCount, cb.windows)) return;
            try
            {
                AllocateShadowBuffer(storefrontEmission, sizeof(StorefrontEmission), "storefront emission", log);
            }
            catch (const std::exception& ex)
            {
                if (FAILED(device->GetDeviceRemovedReason())) throw;
                storefrontEmissionFailed = true;
                log("DXR keeping visibility-only storefront shadows: %s", ex.what());
            }
        }

        bool PrepareShadows(uint32_t& flags, float sunIntensity, bool haveLocal, LogFunction log)
        {
            namespace F = Protocol::ReflectionFlags;
            constexpr auto local = F::LocalShadows | F::Reservoirs;
            constexpr auto shadows = F::SunShadows | local;
            flags &= ~(unavailable & shadows);
            const auto passes = SurfaceShadowPasses(flags, sunIntensity);
            if (!passes) return true;
            // Request both pipelines on the first poll. Each pass owns
            // its scratch, so one failed allocation leaves the other usable.
            bool ready = true;
            auto queue = [&](uint32_t mask, auto& target, const char* name, const auto& code,
                             ComPtr<ID3D12Resource>& scratch, UINT stride, bool active)
            {
                try
                {
                    if (!Pipeline(target, log, name, code))
                    {
                        if (active) ready = false;
                        return;
                    }
                    if (active && !scratch) AllocateShadowBuffer(scratch, stride, name, log);
                }
                catch (const std::exception& ex)
                {
                    if (FAILED(device->GetDeviceRemovedReason())) throw;
                    unavailable |= mask;
                    flags &= ~mask;
                    log("DXR %s disabled: %s", name, ex.what());
                }
            };
            if (passes & SunShadowPass)
                queue(F::SunShadows, psoSunShadows, "TraceSunShadows", DxrTraceSunShadowsShader, sunLighting, sizeof(SunLighting), true);
            if (passes & LocalShadowPass)
                queue(local, psoLocalShadows, "TraceLocalShadows", DxrTraceLocalShadowsShader,
                    localLighting, sizeof(LocalLighting), haveLocal);
            return ready;
        }

        bool PrepareShortLightingHistory(LogFunction log)
        {
            if (fastLighting) return true;
            if (shortHistoryFailed) return false;
            const UINT w = (texWidth + 1) / 2, h = (texHeight + 1) / 2;
            try
            {
                auto first = CreateUavTexture(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT);
                oldFastLighting = CreateUavTexture(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT);
                fastLighting.Swap(first);
                log("DXR short lighting history: %.1f MiB", double(w) * h * 16 / 1048576.0);
                return true;
            }
            catch (const std::exception& ex)
            {
                if (FAILED(device->GetDeviceRemovedReason())) throw;
                shortHistoryFailed = true;
                log("DXR short lighting history unavailable: %s", ex.what());
                return false;
            }
        }

        void PrepareGiHistory(LogFunction log)
        {
            if (giReservoirs || giFailed || !previousLighting) return;
            const UINT w = (texWidth + 1) / 2, h = (texHeight + 1) / 2;
            try
            {
                const UINT count = GiBufferCount(w,h);
                if (!count)
                    throw std::runtime_error("hit buffer exceeds 160 MiB or texture dimension limit");
                const UINT rows = GiStorageRows(w,h);
                if (rows > h * 2)
                {
                    try
                    {
                        auto first = CreateUavTexture(w * 4, rows, DXGI_FORMAT_R32_UINT);
                        oldGiReservoirs = CreateUavTexture(w * 4, rows, DXGI_FORMAT_R32_UINT);
                        giReservoirs.Swap(first);
                        glossyRows = true;
                        log("DXR GI reservoirs: %.1f MiB with separate glossy history", double(w) * rows * 32 / 1048576.0);
                        return;
                    }
                    catch (const std::exception& ex)
                    {
                        if (FAILED(device->GetDeviceRemovedReason())) throw;
                        log("DXR retrying GI with combined history: %s",ex.what());
                    }
                }
                giReservoirs = CreateUavTexture(w * 4, h * 2, DXGI_FORMAT_R32_UINT);
                if (count == 1u)
                {
                    log("DXR diffuse GI hits only: %.1f MiB (history exceeds 160 MiB)", double(w) * h * 32 / 1048576.0);
                    return;
                }
                oldGiReservoirs = CreateUavTexture(w * 4, h * 2, DXGI_FORMAT_R32_UINT);
                log("DXR GI reservoirs: %.1f MiB", double(w) * h * 64 / 1048576.0);
            }
            catch (const std::exception& ex)
            {
                if (FAILED(device->GetDeviceRemovedReason())) throw;
                if (giReservoirs)
                {
                    // TraceDiffuseHits still owns u24. Keep its fresh paths
                    // and the independent filtered lighting history.
                    log("DXR diffuse GI hits only: %.1f MiB (history unavailable: %s)", double(w) * h * 32 / 1048576.0, ex.what());
                    return;
                }
                giFailed = true;
                log("DXR diffuse GI disabled for this size: %s", ex.what());
            }
        }

        ID3D12PipelineState* PrepareSurfaceLighting(uint32_t& flags, bool wantNrd, LogFunction log)
        {
            constexpr auto gi = Protocol::ReflectionFlags::DiffuseGI;
            if ((flags & gi) && !giPipelineFailed) PrepareGiHistory(log);
            flags = SurfaceLightingFlags(flags, previousLighting && giReservoirs, giPipelineFailed);
            if (flags & gi)
            {
                try
                {
                    // Queue both on the first poll. Only a failure switches to NoBounceLighting.
                    const bool hits = Pipeline(psoDiffuseHits, log, "TraceDiffuseHits", DxrTraceDiffuseHitsShader);
                    if (wantNrd)
                    {
                        const bool nrdShade = Pipeline(psoNrdShade, log, "NrdShadeLighting", DxrNrdShadeLightingShader);
                        return hits && nrdShade ? psoNrdShade.Get() : nullptr;
                    }
                    const bool shade = Pipeline(psoShadeLighting, log, "ShadeLighting", DxrShadeLightingShader);
                    return hits && shade ? psoShadeLighting.Get() : nullptr;
                }
                catch (const std::exception& ex)
                {
                    if (FAILED(device->GetDeviceRemovedReason())) throw;
                    giPipelineFailed = true;
                    flags &= ~gi;
                    log("DXR diffuse GI pipeline unavailable: %s", ex.what());
                }
            }
            return Pipeline(psoNoBounce, log, "NoBounceLighting", DxrNoBounceLightingShader) ?
                psoNoBounce.Get() : nullptr;
        }

        bool PrepareCore(LogFunction log)
        {
            bool ready = Pipeline(classify, log, "Classify", DxrClassifyShader);
            if (indirect)
            {
                try
                {
                    ready &= Pipeline(resetTiles, log, "ResetTiles", DxrResetTilesShader);
                    ready &= Pipeline(tileArgs, log, "TileArgs", DxrTileArgsShader);
                }
                catch (const std::exception& ex)
                {
                    indirect.Reset();
                    mappedCounters = nullptr;
                    counters.Reset();
                    log("Optional DXR tile pipeline: %s", ex.what());
                }
            }
            return ready;
        }

        ID3D12PipelineState* PrepareTrace(bool sort, LogFunction log)
        {
            using Variant = Protocol::TraceVariant;
            for (;;)
            {
                const auto variant = tracePlan.Select(directTrace, traceStartup && traceStartup->compact, sort, psoSorted.Get() != nullptr);
                try
                {
                    // Only one unsorted variant can succeed per configuration.
                    // Keep the previous PSO live while a comparison toggle compiles.
                    switch (variant)
                    {
                    case Variant::Sorted:
                        return Pipeline(psoSorted, log, "TraceSorted", DxrTraceSortedShader, traceStartup)
                            ? psoSorted.Get() : psoTrace.Get();
                    case Variant::Original:
                        return Pipeline(psoTrace, log, "Trace", DxrTraceShader, traceStartup)
                            ? psoTrace.Get() : psoSorted.Get();
                    case Variant::Direct:
                        return Pipeline(psoTrace, log, "DirectTrace", DxrDirectTraceShader, traceStartup)
                            ? psoTrace.Get() : nullptr;
                    case Variant::Compact:
                        return Pipeline(psoTrace, log, "CompactTrace", DxrCompactTraceShader)
                            ? psoTrace.Get() : nullptr;
                    }
                }
                catch (const std::runtime_error& ex)
                {
                    if (variant == Variant::Compact || FAILED(device->GetDeviceRemovedReason())) throw;
                    if (variant == Variant::Sorted)
                    {
                        tracePlan.sortedFailed = true;
                        log("DXR keeping original lane order: %s", ex.what());
                    }
                    else
                    {
                        tracePlan.unsortedFailed = true;
                        log("%s. %s", ex.what(), psoSorted ? "Keeping sorted reflections" : "Retrying with compact reflection shading");
                    }
                }
            }
        }

        bool PrepareReflectionFilters(LogFunction log)
        {
            bool ready = true;
            ready &= Pipeline(psoFill, log, "FillReflection", DxrFillReflectionShader);
            ready &= Pipeline(psoTemporal, log, "Temporal", DxrTemporalShader);
            ready &= Pipeline(psoFilter, log, "Filter", DxrFilterShader);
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

        void ResetMeasurements()
        {
            // Forget unconsumed results as well as partial windows. A
            // performance mask can change with older slots still in flight.
            for (auto& queries : timingQueries) queries.count = 0;
            for (auto& queries : volumeQueries) queries.count = 0;
            std::fill_n(counterReady, FrameSlots, false);
            std::fill_n(lensReady, FrameSlots, false);
            std::fill_n(waterProbeReady, FrameSlots, false);
            std::fill_n(timingSumsMs, TimestampsPerFrame - 1, 0.0);
            std::fill_n(events, EventCount, 0ull);
            nrdSamples = 0;
            timingSamples = profiles = 0;
            gridStats = {};
            budgetWindow = {};
            pressure.load = {};
        }

        void ReadCounters(LogFunction log)
        {
            const bool probe = waterProbeReady[slot], profile = counterReady[slot];
            if (!profile && !probe) return;
            waterProbeReady[slot] = counterReady[slot] = false;
            // As with timestamps, the allocator fence protects this slot until reuse.
            const auto* words = mappedCounters + slot * HeaderWords;
            if (lensReady[slot])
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
            if (probe && !waterDetected && words[WaterTileCountIndex])
            {
                waterDetected = true;
                log("DXR water detected in %u tiles", words[WaterTileCountIndex]);
            }
            if (profile)
            {
                for (UINT i = 0; i < ReflectionWave; ++i) events[i] += words[i];
                for (UINT i = ReflectionWave; i < EventCount; ++i) events[i] |= words[i];
            }
            if (!profile || ++profiles < 300) return;
            log("DXR wave widths (bitwise OR, 0 idle) reflection=%llu diffuse=%llu lighting=%llu probes=%llu",
                events[ReflectionWave],events[DiffuseWave],events[LightingWave],events[ProbeWave]);
            log("DXR continuity over %u frames: %llu history resets, %llu host AO changes, %llu host GI changes, %llu guide feedback frames",
                profiles, events[72], events[73], events[74], events[75]);
            log("DXR early exits per frame: %llu pixels before unprojection, %llu single emitter queries, %llu black guides, %llu first blockers",
                events[76]/profiles, events[77]/profiles, events[78]/profiles, events[79]/profiles);
            log("DXR per frame: %llu compacted tiles, %llu receivers, %.1f%% covered by SSR, rays %llu primary, "
                "%llu glass visibility, %llu glass reflection, %llu diffuse/AO, %llu shadows, %llu emissive, %.1f%% cache hits (%llu probes)",
                events[0]/profiles, events[9]/profiles, events[9] ? events[1]*100.0/events[9] : 0.0,
                events[2]/profiles, events[3]/profiles, events[10]/profiles, events[4]/profiles, events[5]/profiles,
                events[8]/profiles, events[7] ? events[6]*100.0/events[7] : 0.0, events[7]/profiles);
            log("DXR selective per frame: %llu surface queries, %llu matches, %llu screen reflections, %llu screen sun blockers",
                events[64]/profiles, events[65]/profiles, events[66]/profiles, events[67]/profiles);
            log("DXR selection per frame: %llu plane reuses, %llu skipped weak guides, %llu screen diffuse hits, %llu fog guides",
                events[68]/profiles, events[69]/profiles, events[70]/profiles, events[71]/profiles);
            if (events[86])
                log("DXR GI shading per frame: %llu/%llu mixed tiles, %llu screen hits, %llu world hits, %llu local-space hits",
                    events[87]/profiles,events[86]/profiles,events[88]/profiles,events[89]/profiles,events[90]/profiles);
            log("DXR lighting per frame: %llu glossy contributions, %llu extended sun blockers, %llu probe seams, "
                "%llu aged cache taps, %llu partial screen blends",
                events[91]/profiles,events[92]/profiles,events[93]/profiles,events[94]/profiles,events[95]/profiles);
            if (events[84])
                log("DXR decals per frame: %llu candidate segments, %llu culled", events[84]/profiles, events[85]/profiles);
            if (events[80])
                log("DXR paired spots per frame: %llu receivers, %llu second tests, %llu partially blocked, %llu single tests",
                    events[80]/profiles, events[81]/profiles, events[82]/profiles, events[83]/profiles);
            log("DXR reuse per frame: surface %llu/%llu, SSR edge skips %llu, stable tile skips %llu, GI links %llu/%llu, specular rays %llu, lighting skips %llu, world sun hits %llu",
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
            if (events[11] || events[WaterTileCountIndex])
                log("DXR water per frame: %.1f occupied tiles, %llu samples, %llu reflection rays, %llu shadow rays, %llu refraction rays, %llu bottom hits",
                    double(events[WaterTileCountIndex])/profiles, events[11]/profiles, events[12]/profiles, events[13]/profiles, events[14]/profiles, events[15]/profiles);
            std::fill_n(events, EventCount, 0ull);
            profiles = 0;
        }

        uint32_t ReadTimings(LogFunction log)
        {
            auto& queries = timingQueries[slot];
            if (!mappedTicks || !queries.count) return 0;
            // The allocator fence has retired this slot. Consume it once,
            // including when the timestamp sequence was invalid.
            const auto* ticks = mappedTicks + slot * TimestampsPerFrame;
            const double toMs = 1000.0 / double(timestampFreq);
            const UINT last = queries.count;
            const double beforeWater = timingSumsMs[13];
            const bool valid = queries.Accumulate(ticks, toMs, timingSumsMs);
            if (valid && std::find(queries.stages,queries.stages + last,NrdStage) != queries.stages + last)
                ++nrdSamples;
            queries.count = 0;
            if (!valid) return 0;
            const double total = double(ticks[last] - ticks[0]) * toMs;
            // Measure actual DXR submissions, never generated frames or presentation waits.
            // Normalize each sample by its submitted budget so moving targets cannot starve this window.
            uint32_t gpuUs = 0;
            if (pressure.RecordSubmission(total, targetAtSubmit[slot], budgetGeneration[slot]))
                gpuUs = uint32_t(total * 1000.0 + 0.5);
            if (!timingSamples)
            {
                minWidth = maxWidth = widthAtSubmit[slot];
                minHeight = maxHeight = heightAtSubmit[slot];
                asyncProbes = asyncVolumes = 0;
                giStats = {};
                volumeTimes = {};
                waterStats = {};
            }
            if (waterSampleAtSubmit[slot] && mappedCounters)
                waterStats.Record(mappedCounters[slot * HeaderWords + WaterTileCountIndex],timingSumsMs[13] - beforeWater);
            if (volumeQueries[slot].count && asyncAtSubmit[slot])
                volumeTimes.Record(volumeQueries[slot], mappedTicks + VolumeQueryBase(slot), volumeTicksPerMs[slot]);
            minWidth = (std::min)(minWidth, widthAtSubmit[slot]);
            minHeight = (std::min)(minHeight, heightAtSubmit[slot]);
            maxWidth = (std::max)(maxWidth, widthAtSubmit[slot]);
            maxHeight = (std::max)(maxHeight, heightAtSubmit[slot]);
            asyncProbes += (asyncAtSubmit[slot] & Protocol::ReflectionFlags::Probes) != 0;
            asyncVolumes += (asyncAtSubmit[slot] & Protocol::ReflectionFlags::Fog) != 0;
            gridStats.Record(gridAtSubmit[slot]);
            giStats.Record(giAtSubmit[slot]);
            budgetWindow.Record(total,targetAtSubmit[slot],pressureAtSubmit[slot]);
            gpuMs[timingSamples] = total;
            ++timingSamples;
            if (timingSamples == std::size(gpuMs))
            {
                const double inv = 1.0 / double(timingSamples);
                // Preserve the aggregate trace time for existing log parsers.
                const double tTrace = (timingSumsMs[0]+timingSumsMs[1]+timingSumsMs[2]) * inv;
                log("DXR trace GPU avg ms: prepare %.3f, classify %.3f, reflections %.3f",
                    timingSumsMs[0]*inv, timingSumsMs[1]*inv, timingSumsMs[2]*inv);
                if (gridStats.Builds() || gridStats.reused)
                    log("DXR light grid: %u builds, %u reused, %u inactive, builds by reset %u key %u height %u, reused across heights %u",
                        gridStats.Builds(), gridStats.reused, timingSamples - gridStats.Builds() - gridStats.reused,
                        gridStats.resets, gridStats.changed, gridStats.height, gridStats.band);
                if (giStats.traced)
                    log("DXR GI coverage: %u/%u traced frames with screen GI, %u continuous entries, first frame %u",
                        giStats.mixed, giStats.traced, giStats.entries, giStats.firstEntry);
                const double tFill = timingSumsMs[3] * inv;
                const double tTemp = timingSumsMs[4] * inv;
                const double tFilter = timingSumsMs[5] * inv;
                const double tGlass = timingSumsMs[6] * inv;
                // Keep the aggregate surface and resolve times for existing log parsers.
                const double tSurface = (timingSumsMs[9] + timingSumsMs[10] + timingSumsMs[11] + timingSumsMs[12] + timingSumsMs[NrdStage]) * inv;
                const double tResolve = (timingSumsMs[14] + timingSumsMs[15] + timingSumsMs[16]) * inv;
                const double tLighting = (timingSumsMs[7] + timingSumsMs[8] + timingSumsMs[13]) * inv + tSurface + tResolve;
                log("DXR GPU (%u frames avg): total %.2f ms (trace %.2f, fill %.2f, temporal %.2f, filter %.2f, glass %.2f, lighting %.2f)",
                    timingSamples, tTrace + tFill + tTemp + tFilter + tGlass + tLighting, tTrace, tFill, tTemp, tFilter, tGlass, tLighting);
                if (tLighting > 0)
                    log("DXR lighting GPU avg ms: probes %.2f, fog %.2f, surface %.2f, water %.2f, resolve %.2f (surface includes diffuse traversal %.2f)",
                        timingSumsMs[7] * inv, timingSumsMs[8] * inv, tSurface,
                        timingSumsMs[13] * inv, tResolve, timingSumsMs[9] * inv);
                if (waterStats.dry || waterStats.wet)
                    log("DXR water dispatch: dry %.3f ms (%u samples), wet %.3f ms (%u samples, %.1f tiles per wet frame)",
                        waterStats.MeanDryMs(), waterStats.dry, waterStats.MeanWetMs(), waterStats.wet, waterStats.MeanTiles());
                if (tSurface > 0)
                    log("DXR surface GPU avg ms: diffuse hits %.3f, sun %.3f, local %.3f, shading and history %.3f",
                        timingSumsMs[9]*inv, timingSumsMs[10]*inv, timingSumsMs[11]*inv, timingSumsMs[12]*inv);
                if (nrdSamples)
                    log("DXR NRD REBLUR_DIFFUSE GPU avg %.3f ms (%u frames)",timingSumsMs[NrdStage]/nrdSamples,nrdSamples);
                nrdSamples = 0;
                if (tResolve > 0)
                    log("DXR resolve GPU avg ms: join and setup %.3f, dispatch %.3f, output %.3f",
                        timingSumsMs[14]*inv, timingSumsMs[15]*inv, timingSumsMs[16]*inv);
                std::sort(gpuMs, gpuMs + timingSamples);
                const auto percentile = [&](UINT p) { return gpuMs[(timingSamples * p + 99) / 100 - 1]; };
                const double median = (gpuMs[(timingSamples - 1) / 2] + gpuMs[timingSamples / 2]) * 0.5;
                log("DXR GPU window: median %.2f ms, width %u-%u, height %u-%u, async probes %u frames, async fog %u frames",
                    median, minWidth, maxWidth, minHeight, maxHeight, asyncProbes, asyncVolumes);
                if (volumeTimes.samples[0] || volumeTimes.samples[1])
                    log("DXR compute GPU avg ms: probes %.3f (%u samples), fog %.3f (%u samples)",
                        volumeTimes.Mean(0), volumeTimes.samples[0], volumeTimes.Mean(1), volumeTimes.samples[1]);
                log("DXR GPU p95 %.2f ms p99 %.2f ms, target %.2f ms, pressure %.3f",
                    percentile(95), percentile(99), pressure.targetMs, pressure.value);
                if (budgetWindow.samples)
                    log("DXR submitted budget: %u/%u frames over target, average %.2f ms (%.2f to %.2f), average effective pressure %.3f",
                        budgetWindow.over, budgetWindow.samples, budgetWindow.MeanTarget(),
                        budgetWindow.minTarget, budgetWindow.maxTarget, budgetWindow.MeanPressure());
                budgetWindow = {};
                for (auto& s : timingSumsMs)
                    s = 0.0;
                timingSamples = 0;
                gridStats = {};
            }
            return gpuUs;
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

            D3D12_ROOT_PARAMETER params[6]{};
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
            rsDesc.NumParameters = 6;
            rsDesc.pParameters = params;
            D3D12_STATIC_SAMPLER_DESC samplers[3]{};
            samplers[0] = DxrScene::LinearClampSampler();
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
                void* mapped = nullptr;
                if (FAILED(counters->Map(0, nullptr, &mapped)) || !mapped)
                {
                    counters.Reset();
                    log("DXR counter readback unavailable, using direct water warmup");
                }
                else mappedCounters = static_cast<const uint32_t*>(mapped);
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
                qhDesc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
                qhDesc.Count = VolumeQueryBase(FrameSlots);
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
                    void* mapped = nullptr;
                    if (FAILED(device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc,
                            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&queryReadback))) ||
                        FAILED(queryReadback->Map(0, nullptr, &mapped)) || !mapped)
                    {
                        queryHeap.Reset();
                        queryReadback.Reset();
                    }
                    else mappedTicks = static_cast<const uint64_t*>(mapped);
                }
            }
            cacheCleared = false;
            initialized = true;
        }


        void ReleaseSizeDependent()
        {
            nrdDiffuse.Release();
            lastNrd = false;
            lightingGbuffer.Reset();
            receiverMaterials.Reset();
            materialsFailed = lastReceiverMaterials = false;
            workList.Reset();
            dispatchArgs.Reset();
            ReleaseReflectionTargets();
            lightingDelta.Reset();
            litComposite.Reset();
            previousLighting.Reset();
            lightingSurface.Reset();
            previousSurface.Reset();
            blockers.Reset();
            blockersValid = blockersFailed = false;
            fastLighting.Reset();
            oldFastLighting.Reset();
            shortHistoryFailed = false;
            probes.Reset();
            nextProbes.Reset();
            probeReady = false;
            froxels.Reset();
            layerHistory.Reset();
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
            lastTiledWater = false;
            reservoirs.Reset();
            previousReservoirs.Reset();
            giReservoirs.Reset();
            oldGiReservoirs.Reset();
            receivers.Reset();
            sunLighting.Reset();
            localLighting.Reset();
            storefrontEmission.Reset();
            storefrontEmissionFailed = false;
            receiverFailed = false;
            giFailed = lastGi = glossyRows = false;
            lastSurface = lastShortHistory = lastLocalReservoirs = false;
            unavailable = 0;
            texWidth = texHeight = 0;
            hasHistory = false;
        }

        void ReleaseReflectionTargets()
        {
            gbuffer.Reset();
            reflectionGuide.Reset();
            reflectionMotion.Reset();
            glassHitDistance.Reset();
            glassHistoryFailed = false;
            previousGlass = wroteReflection = wroteMotion = false;
            mirrorLayer.Reset();
            for (auto& target : reflectionHistory) target = {};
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
            for (auto& target : reflectionHistory)
            {
                target.color = CreateUavTexture(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT);
                target.geometry = CreateUavTexture(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT);
            }
            hasHistory = false;
        }

        // The first EventCount words are profiling counters even in water-only mode.
        void CreateTileBuffers(uint32_t w, uint32_t h)
        {
            if (indirect)
            {
                try
                {
                    workList = MakeBuffer(4 * WorkListWords(w,h));
                    dispatchArgs = MakeBuffer(2 * sizeof(D3D12_DISPATCH_ARGUMENTS));
                }
                catch (const std::exception&)
                {
                    workList.Reset();
                    dispatchArgs.Reset();
                }
            }
        }

        void WriteDescriptors(const DxrScene::Scene& scene, const RenderScene::DX12::ScreenInputs& inputs,
            const RenderScene::DX12::Targets& targets, uint32_t flags, bool traceGlass)
        {
            // Use one HDR source for all secondary taps. The flag still
            // distinguishes a real pre-fog capture for panes and lens replay.
            auto* secondaryColor = (flags & Protocol::ReflectionFlags::HasGlassSceneColor) ? inputs.glassColor : inputs.color;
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
            uploadedBindless[slot].SyncFrom(scene.BindlessVersions(), !bindlessInitialized[slot], [&](UINT bi)
            {
                ID3D12Resource* bt = scene.BindlessTexture(bi);
                D3D12_SHADER_RESOURCE_VIEW_DESC bd{};
                bd.Format = bt ? scene.BindlessFormat(bi) : DXGI_FORMAT_R8G8B8A8_UNORM;
                bd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                bd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                bd.Texture2D.MipLevels = bt ? UINT(-1) : 1u;
                device->CreateShaderResourceView(bt, &bd, CpuHandle(BindlessBase + bi));
            });
            bindlessInitialized[slot] = true;
            makeTexSrv(1, inputs.depth, DXGI_FORMAT_R32_FLOAT);
            makeTexSrv(2, inputs.color, DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexSrv(3, inputs.normal, DXGI_FORMAT_B8G8R8A8_UNORM);
            makeTexSrv(4, inputs.specular, DXGI_FORMAT_B8G8R8A8_UNORM);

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
            D3D12_SHADER_RESOURCE_VIEW_DESC atlas{};
            atlas.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            atlas.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            atlas.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            atlas.Texture2DArray.ArraySize = SurfaceAtlas::Count;
            atlas.Texture2DArray.MipLevels = SurfaceAtlas::Levels;
            device->CreateShaderResourceView(scene.SurfaceDetails(),&atlas,CpuHandle(21));
            makeTexSrv(9, inputs.ssr, DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexSrv(10, secondaryColor, DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexSrv(11, inputs.diffuse, DXGI_FORMAT_B8G8R8A8_UNORM);
            makeTexSrv(12, inputs.motion, DXGI_FORMAT_R16G16_FLOAT);
            makeTexSrv(13, inputs.reactive, DXGI_FORMAT_R16_FLOAT);
            makeTexSrv(14, inputs.water, DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexSrv(15, inputs.material, DXGI_FORMAT_R16_FLOAT);
            makeTexSrv(16, inputs.environment, DXGI_FORMAT_R16G16B16A16_FLOAT);

            auto makeTexUav = [&](UINT slot, ID3D12Resource* res, DXGI_FORMAT fmt)
            {
                D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
                desc.Format = fmt;
                desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                device->CreateUnorderedAccessView(res, nullptr, &desc, CpuHandle(slot));
            };
            nrdDiffuse.BindTextures([&](UINT i, ID3D12Resource* resource, DXGI_FORMAT fmt) {
                makeTexUav(UavBase + 42 + i,resource,fmt);
            });
            makeTexUav(UavBase + 0, targets.reflection, DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 1, reflectionGuide.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            // Resolve parity once for this descriptor page. Classify and
            // Temporal write the destination that Filter reads in this frame.
            const auto& prior = reflectionHistory[parity];
            const auto& destination = reflectionHistory[parity ^ 1u];
            makeTexUav(UavBase + 2, prior.color.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 3, destination.color.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 4, prior.geometry.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 5, destination.geometry.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 30, blockers.Get(), DXGI_FORMAT_R32_UINT);
            makeTexUav(UavBase + 28, fastLighting.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 29, oldFastLighting.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 27, mirrorLayer.Get(), DXGI_FORMAT_R32_UINT);
            makeTexUav(UavBase + 26, glassHitDistance.Get(), DXGI_FORMAT_R32_FLOAT);
            makeTexUav(UavBase + 7, traceGlass ? targets.glass : nullptr, DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 8, reflectionMotion.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 9, lightingDelta.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 10, targets.hdr ? targets.hdr : litComposite.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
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
            bufferView(35, receivers.Get(), sizeof(PreparedReceiver));
            bufferView(36, gbuffer ? gbuffer.Get() : lightingGbuffer.Get(), sizeof(uint32_t));
            bufferView(37, layerHistory.Get(), MirrorStride);
            bufferView(38, receiverMaterials.Get());
            bufferView(39, sunLighting.Get(), sizeof(SunLighting));
            bufferView(40, localLighting.Get(), sizeof(LocalLighting));
            bufferView(41, storefrontEmission.Get(), sizeof(StorefrontEmission));
            bufferView(32, fogCells.Get(), 16);
            bufferView(33, oldFogCells.Get(), 16);
            bufferView(12, dispatchArgs.Get());
            makeTexUav(UavBase + 13, previousLighting.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 14, lightingSurface.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(UavBase + 15, previousSurface.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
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
