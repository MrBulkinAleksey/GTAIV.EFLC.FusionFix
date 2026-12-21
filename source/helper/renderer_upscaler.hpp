#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "renderer/display_transfer.hpp"
#include "renderer/frame_pacing.hpp"
#include "renderer/temporal_filter.hpp"

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_helpers.h>

#include "renderer_fidelityfx.hpp"
#include <ffx_upscale.h>
#include <ffx_framegeneration.h>
#include <dx12/ffx_api_dx12.h>
#include <dx12/ffx_api_framegeneration_dx12.h>

namespace RenderScene::DX12
{
    using UpscalerLog = void (*)(const char*, ...);

    enum class UpscalerBackend : uint32_t
    {
        None = 0,
        Auto = 1,
        FSR  = 2,
        DLSS = 3,
    };

    enum class FrameGenBackend : uint32_t
    {
        None = 0,
        Auto = 1,
        FSR  = 2,
    };

    enum class QualityPreset : uint32_t
    {
        Native           = 0,
        Quality          = 1,
        Balanced         = 2,
        Performance      = 3,
        UltraPerformance = 4,
    };

    using RenderScene::RenderDimensions;
    using RenderScene::JitterPhaseCount;
    using RenderScene::JitterSample;
    using RenderScene::HaltonSequence;

    inline float QualityScaleFactor(QualityPreset preset)
    {
        switch (preset)
        {
        case QualityPreset::Quality:          return 1.5f;
        case QualityPreset::Balanced:         return 1.7f;
        case QualityPreset::Performance:      return 2.0f;
        case QualityPreset::UltraPerformance: return 3.0f;
        default:                              return 1.0f;
        }
    }

    inline RenderDimensions ComputeRenderSize(uint32_t displayWidth, uint32_t displayHeight, QualityPreset preset)
    {
        const float factor = QualityScaleFactor(preset);
        auto roundEven = [](float v) -> uint32_t
        {
            const uint32_t r = static_cast<uint32_t>((std::max)(16.0f, std::round(v)));
            return (r + 1u) & ~1u;
        };
        if (factor <= 1.0f) return { displayWidth, displayHeight };
        return {
            (std::min)(displayWidth, roundEven(float(displayWidth) / factor)),
            (std::min)(displayHeight, roundEven(float(displayHeight) / factor))
        };
    }

    inline JitterSample HaltonJitter(uint32_t frameIndex, uint32_t renderWidth, uint32_t displayWidth)
    {
        return TemporalJitter(frameIndex, JitterPhaseCount(renderWidth, displayWidth));
    }

    struct UpscaleInputs
    {
        ID3D12Resource* color = nullptr;
        ID3D12Resource* depth = nullptr;
        ID3D12Resource* motion = nullptr;
        ID3D12Resource* reactive = nullptr;
        ID3D12Resource* composition = nullptr;
        // Optional G-buffer guides for future Ray Reconstruction backends.
        ID3D12Resource* diffuseAlbedo = nullptr;
        ID3D12Resource* specularAlbedo = nullptr;
        ID3D12Resource* normalRoughness = nullptr;
        ID3D12Resource* specularHitDistance = nullptr;
        ID3D12Resource* output = nullptr;
        uint32_t renderWidth = 0;
        uint32_t renderHeight = 0;
        uint32_t displayWidth = 0;
        uint32_t displayHeight = 0;
        float jitterX = 0.0f;
        float jitterY = 0.0f;
        float motionScaleX = 1.0f;
        float motionScaleY = 1.0f;
        float sharpness = 0.0f;
        float frameTimeMs = 16.6667f;
        float cameraNear = 0.1f;
        float cameraFar = 1000.0f;
        float cameraFovY = 0.785398f;
        bool reset = false;
    };

    struct FrameGenInputs
    {
        ID3D12Resource* depth = nullptr;
        ID3D12Resource* motion = nullptr;
        ID3D12Resource* presentColor = nullptr;
        ID3D12Resource* hudLess = nullptr;
        ID3D12Resource* generatedOutput = nullptr;
        uint64_t frameId = 0;
        uint32_t renderWidth = 0;
        uint32_t renderHeight = 0;
        float jitterX = 0.0f;
        float jitterY = 0.0f;
        float motionScaleX = 1.0f;
        float motionScaleY = 1.0f;
        float frameTimeMs = 16.6667f;
        float cameraNear = 0.1f;
        float cameraFar = 1000.0f;
        float cameraFovY = 0.785398f;
        float cameraPosition[3]{};
        float cameraUp[3]{ 0.0f, 0.0f, 1.0f };
        float cameraRight[3]{ 1.0f, 0.0f, 0.0f };
        float cameraForward[3]{ 0.0f, 1.0f, 0.0f };
        float maxLuminance = DefaultGenerationPeakNits;
        bool reset = false;
    };

    inline constexpr char DefaultNgxProjectId[] = "1b4f6c2e-9a3d-4e57-8c21-6f0d3b7a9e14";

    // NGX keeps using the feature search paths after initialization.
    // Keep their storage with the owner of the SDK context until shutdown.
    class NgxInitialization
    {
        std::vector<std::wstring> paths;
        std::vector<const wchar_t*> pointers;
        std::string project;

    public:
        NgxInitialization() = default;
        NgxInitialization(const NgxInitialization&) = delete;
        NgxInitialization& operator=(const NgxInitialization&) = delete;

        NVSDK_NGX_Result Init(ID3D12Device* device, const std::vector<std::wstring>& searchPaths,
                              const std::wstring& dataPath, const char* projectId = DefaultNgxProjectId)
        {
            project = projectId && *projectId ? projectId : DefaultNgxProjectId;
            paths = searchPaths;
            pointers.clear();
            pointers.reserve(paths.size());
            for (const auto& path : paths) pointers.push_back(path.c_str());
            NVSDK_NGX_FeatureCommonInfo info{};
            info.PathListInfo.Path = pointers.data();
            info.PathListInfo.Length = static_cast<unsigned int>(pointers.size());
            return NVSDK_NGX_D3D12_Init_with_ProjectID(project.c_str(), NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0",
                dataPath.c_str(), device, &info, NVSDK_NGX_Version_API);
        }
    };

    inline NVSDK_NGX_PerfQuality_Value DlssQuality(uint32_t width, uint32_t outputWidth)
    {
        if (width >= outputWidth) return NVSDK_NGX_PerfQuality_Value_DLAA;
        const float scale = float(width) / float(outputWidth);
        if (scale >= 0.62f) return NVSDK_NGX_PerfQuality_Value_MaxQuality;
        if (scale >= 0.54f) return NVSDK_NGX_PerfQuality_Value_Balanced;
        if (scale >= 0.42f) return NVSDK_NGX_PerfQuality_Value_MaxPerf;
        return NVSDK_NGX_PerfQuality_Value_UltraPerformance;
    }

    inline auto CreateDlssFeature(ID3D12GraphicsCommandList* cmd, NVSDK_NGX_Parameter* ngxParameters,
        NVSDK_NGX_Handle*& dlssFeature, uint32_t maxRenderW, uint32_t maxRenderH,
        uint32_t displayW, uint32_t displayH, uint32_t dlssPreset)
    {
        for (auto hint : { NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA,
                           NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality,
                           NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced,
                           NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance,
                           NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance,
                           NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality })
            NVSDK_NGX_Parameter_SetUI(ngxParameters, hint, dlssPreset);

        NVSDK_NGX_DLSS_Create_Params create{};
        create.Feature.InWidth = maxRenderW;
        create.Feature.InHeight = maxRenderH;
        create.Feature.InTargetWidth = displayW;
        create.Feature.InTargetHeight = displayH;
        create.Feature.InPerfQualityValue = DlssQuality(maxRenderW, displayW);
        create.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_IsHDR |
            NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
        create.InEnableOutputSubrects = false;

        return NGX_D3D12_CREATE_DLSS_EXT(cmd, 1, 1, &dlssFeature, ngxParameters, &create);
    }

    // Upscaling and frame generation are separate providers. A host may
    // pair NVIDIA upscaling with AMD interpolation without an FSR upscaler.
    struct FidelityFxSupport
    {
        bool upscale = false;
        bool generate = false;
    };

    inline FidelityFxSupport QueryFidelityFxSupport(const ffxFunctions& api, ID3D12Device* device,
                                                    UpscalerLog log = nullptr)
    {
        if (!api.Query || !api.Dispatch || !api.CreateContext || !api.DestroyContext) return {};
        const auto available = [&](uint64_t type, const char* effect)
        {
            uint64_t count = 0;
            ffxQueryDescGetVersions query{};
            query.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
            query.createDescType = type;
            query.device = device;
            query.outputCount = &count;
            if (api.Query(nullptr, &query.header) != FFX_API_RETURN_OK || !count) return false;

            // Names are diagnostic only. A failed second query cannot
            // invalidate the provider count returned by the first one.
            if (log)
            {
                std::vector<const char*> names(count);
                query.versionNames = names.data();
                if (api.Query(nullptr, &query.header) == FFX_API_RETURN_OK)
                    for (size_t i = 0; i < names.size() && i < count; ++i)
                        log("%s version available: %s", effect, names[i] ? names[i] : "?");
            }
            return true;
        };
        return { available(FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, "FSR"),
            api.Configure && available(FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION, "Frame generation") };
    }

    // Create immediately while the chained backend and version descriptors
    // are alive. Dynamic frames use an active rectangle in the max allocation.
    inline auto CreateFsrUpscaleContext(const ffxFunctions& ffx, ID3D12Device* device, ffxContext& fsrContext,
        uint32_t maxRenderW, uint32_t maxRenderH, uint32_t displayW, uint32_t displayH, bool dynamicRes)
    {
        ffxCreateBackendDX12Desc backend{};
        backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
        backend.device = device;

        ffxCreateContextDescUpscale create{};
        create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
        create.header.pNext = &backend.header;
        create.flags = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
        if (dynamicRes) create.flags |= FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION;
        create.maxRenderSize = { maxRenderW, maxRenderH };
        create.maxUpscaleSize = { displayW, displayH };

        return ffx.CreateContext(&fsrContext, &create.header, nullptr);
    }

    // Older DLLs can reject the API version in an otherwise compatible
    // descriptor. Never retry a device, allocation or execution failure.
    inline bool CanRetryFidelityFxVersion(ffxReturnCode_t result)
    {
        return result == FFX_API_RETURN_ERROR_PARAMETER || result == FFX_API_RETURN_NO_PROVIDER ||
            result == FFX_API_RETURN_PROVIDER_NO_SUPPORT_NEW_DESCTYPE;
    }

    inline auto CreateFsrFrameGenContext(const ffxFunctions& ffx, ID3D12Device* device, ffxContext& fgContext,
        uint32_t maxRenderW, uint32_t maxRenderH, uint32_t displayW, uint32_t displayH, bool hdr, bool eightBit, bool async)
    {
        ffxCreateBackendDX12Desc backend{};
        backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
        backend.device = device;

        ffxCreateContextDescFrameGenerationVersion version{};
        version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
        version.header.pNext = &backend.header;
        version.version = FFX_FRAMEGENERATION_VERSION;

        ffxCreateContextDescFrameGeneration create{};
        create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
        create.header.pNext = &version.header;
        create.flags = hdr ? FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE : 0;
        if (async) create.flags |= FFX_FRAMEGENERATION_ENABLE_ASYNC_WORKLOAD_SUPPORT;
        create.displaySize = { displayW, displayH };
        create.maxRenderSize = { maxRenderW, maxRenderH };
        create.backBufferFormat = eightBit ? FFX_API_SURFACE_FORMAT_B8G8R8A8_UNORM : FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT;

        auto result = ffx.CreateContext(&fgContext, &create.header, nullptr);
        if (!fgContext && CanRetryFidelityFxVersion(result))
        {
            // SDK 2.3 used the same PrepareV2 and dispatch layouts.
            version.version = FFX_FRAMEGENERATION_MAKE_VERSION(4, 0, 1);
            result = ffx.CreateContext(&fgContext, &create.header, nullptr);
        }
        return result;
    }

    // Shared by the standalone renderer and the IPC helper. Resource
    // selection, command submission and presentation remain host-owned.
    inline NVSDK_NGX_D3D12_DLSS_Eval_Params MakeDlssEvaluation(const UpscaleInputs& in)
    {
        NVSDK_NGX_D3D12_DLSS_Eval_Params eval{};
        eval.Feature.pInColor = in.color;
        eval.Feature.pInOutput = in.output;
        eval.pInDepth = in.depth;
        eval.pInMotionVectors = in.motion;
        eval.InJitterOffsetX = in.jitterX;
        eval.InJitterOffsetY = in.jitterY;
        eval.InRenderSubrectDimensions = { in.renderWidth, in.renderHeight };
        const auto timing = ResolveTemporalTiming(in.frameTimeMs,in.reset);
        eval.InReset = timing.reset ? 1 : 0;
        eval.InMVScaleX = in.motionScaleX;
        eval.InMVScaleY = in.motionScaleY;
        eval.InPreExposure = 1.0f;
        eval.InExposureScale = 1.0f;
        eval.InFrameTimeDeltaInMsec = timing.milliseconds;
        return eval;
    }

    inline ffxDispatchDescUpscale MakeFsrDispatch(ID3D12GraphicsCommandList* cmd, const UpscaleInputs& in)
    {
        ffxDispatchDescUpscale dispatch{};
        dispatch.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
        dispatch.commandList = cmd;
        dispatch.color = ffxApiGetResourceDX12(in.color, FFX_API_RESOURCE_STATE_COMPUTE_READ);
        dispatch.depth = ffxApiGetResourceDX12(in.depth, FFX_API_RESOURCE_STATE_COMPUTE_READ);
        dispatch.motionVectors = ffxApiGetResourceDX12(in.motion, FFX_API_RESOURCE_STATE_COMPUTE_READ);
        if (in.reactive)
            dispatch.reactive = ffxApiGetResourceDX12(in.reactive, FFX_API_RESOURCE_STATE_COMPUTE_READ);
        if (in.composition)
            dispatch.transparencyAndComposition = ffxApiGetResourceDX12(in.composition, FFX_API_RESOURCE_STATE_COMPUTE_READ);
        dispatch.output = ffxApiGetResourceDX12(in.output, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
        dispatch.jitterOffset = { in.jitterX, in.jitterY };
        dispatch.motionVectorScale = { in.motionScaleX, in.motionScaleY };
        dispatch.renderSize = { in.renderWidth, in.renderHeight };
        dispatch.upscaleSize = { in.displayWidth, in.displayHeight };
        dispatch.enableSharpening = in.sharpness > 0.0f;
        dispatch.sharpness = in.sharpness;
        const auto timing = ResolveTemporalTiming(in.frameTimeMs,in.reset);
        dispatch.frameTimeDelta = timing.milliseconds;
        dispatch.preExposure = 1.0f;
        dispatch.reset = timing.reset;
        dispatch.cameraNear = in.cameraNear;
        dispatch.cameraFar = in.cameraFar;
        dispatch.cameraFovAngleVertical = in.cameraFovY;
        dispatch.viewSpaceToMetersFactor = 1.0f;
        return dispatch;
    }

    inline ffxDispatchDescFrameGenerationPrepareV2 MakeFrameGenPrepare(ID3D12GraphicsCommandList* cmd, const FrameGenInputs& in)
    {
        ffxDispatchDescFrameGenerationPrepareV2 prepare{};
        prepare.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
        prepare.frameID = in.frameId;
        prepare.flags = FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;
        prepare.commandList = cmd;
        prepare.renderSize = { in.renderWidth, in.renderHeight };
        prepare.jitterOffset = { in.jitterX, in.jitterY };
        prepare.motionVectorScale = { in.motionScaleX, in.motionScaleY };
        const auto timing = ResolveTemporalTiming(in.frameTimeMs,in.reset);
        prepare.frameTimeDelta = timing.milliseconds;
        prepare.reset = timing.reset;
        prepare.cameraNear = in.cameraNear;
        prepare.cameraFar = in.cameraFar;
        prepare.cameraFovAngleVertical = in.cameraFovY;
        prepare.viewSpaceToMetersFactor = 1.0f;
        prepare.depth = ffxApiGetResourceDX12(in.depth, FFX_API_RESOURCE_STATE_COMPUTE_READ);
        prepare.motionVectors = ffxApiGetResourceDX12(in.motion, FFX_API_RESOURCE_STATE_COMPUTE_READ);
        for (int i = 0; i < 3; ++i)
        {
            prepare.cameraPosition[i] = in.cameraPosition[i];
            prepare.cameraUp[i] = in.cameraUp[i];
            prepare.cameraRight[i] = in.cameraRight[i];
            prepare.cameraForward[i] = in.cameraForward[i];
        }
        return prepare;
    }

    inline void SetFrameGenColor(ffxDispatchDescFrameGeneration& dispatch, bool hdr, float peakNits)
    {
        dispatch.backbufferTransferFunction = hdr ?
            FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SCRGB : FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
        dispatch.minMaxLuminance[0] = 0.0f;
        dispatch.minMaxLuminance[1] = GenerationPeakNits(hdr, peakNits);
    }

    inline ffxDispatchDescFrameGeneration MakeFrameGenDispatch(ID3D12GraphicsCommandList* cmd, const FrameGenInputs& in,
        uint32_t displayWidth, uint32_t displayHeight, bool hdr)
    {
        ffxDispatchDescFrameGeneration dispatch{};
        dispatch.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION;
        dispatch.commandList = cmd;
        dispatch.presentColor = ffxApiGetResourceDX12(in.presentColor, FFX_API_RESOURCE_STATE_COMPUTE_READ);
        dispatch.outputs[0] = ffxApiGetResourceDX12(in.generatedOutput, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
        dispatch.numGeneratedFrames = 1;
        dispatch.reset = in.reset;
        SetFrameGenColor(dispatch, hdr, in.maxLuminance);
        dispatch.generationRect = { 0, 0, int32_t(displayWidth), int32_t(displayHeight) };
        dispatch.frameID = in.frameId;
        return dispatch;
    }

    // One NGX session per host. A mode change drops only the feature.
    class DlssRuntime
    {
        NgxInitialization ngx;
        ID3D12Device* device = nullptr;
        NVSDK_NGX_Parameter* parameters = nullptr;
        NVSDK_NGX_Handle* feature = nullptr;

        static bool Probe(std::string& message)
        {
            NVSDK_NGX_Parameter* raw = nullptr;
            const auto result = NVSDK_NGX_D3D12_GetCapabilityParameters(&raw);
            std::unique_ptr<NVSDK_NGX_Parameter, decltype(&NVSDK_NGX_D3D12_DestroyParameters)>
                capabilities(raw, &NVSDK_NGX_D3D12_DestroyParameters);
            if (NVSDK_NGX_FAILED(result) || !capabilities)
            {
                message = "NGX capability parameters are not available";
                return false;
            }

            int supported = 0;
            int needsUpdatedDriver = 0;
            NVSDK_NGX_Parameter_GetI(capabilities.get(), NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &needsUpdatedDriver);
            const auto queried = NVSDK_NGX_Parameter_GetI(capabilities.get(), NVSDK_NGX_Parameter_SuperSampling_Available, &supported);
            if (NVSDK_NGX_FAILED(queried) || !supported)
            {
                message = needsUpdatedDriver ? "DLSS needs a newer NVIDIA driver" : "DLSS is not supported: no RTX GPU or nvngx_dlss.dll not found";
                return false;
            }
            return true;
        }

    public:
        ~DlssRuntime() { Shutdown(); }
        bool Available() const { return parameters != nullptr; }

        bool Init(ID3D12Device* d3d, const std::vector<std::wstring>& searchPaths,
                  const std::wstring& dataPath, std::string& message, const char* projectId = DefaultNgxProjectId)
        {
            Shutdown();
            if (!d3d)
            {
                message = "NGX requires a D3D12 device";
                return false;
            }
            const auto result = ngx.Init(d3d, searchPaths, dataPath, projectId);
            if (NVSDK_NGX_FAILED(result))
            {
                message = "NGX initialization failed: " + std::to_string(static_cast<uint32_t>(result));
                return false;
            }
            device = d3d;
            if (!Probe(message))
            {
                Shutdown();
                return false;
            }
            if (NVSDK_NGX_FAILED(NVSDK_NGX_D3D12_AllocateParameters(&parameters)) || !parameters)
            {
                message = "NGX parameters could not be allocated";
                Shutdown();
                return false;
            }
            message = "DLSS available";
            return true;
        }

        bool Create(ID3D12GraphicsCommandList* cmd, uint32_t width, uint32_t height,
                    uint32_t outputWidth, uint32_t outputHeight, uint32_t preset, UpscalerLog log = nullptr)
        {
            Release();
            if (!Available() || !cmd || !width || !height || !outputWidth || !outputHeight) return false;

            auto result = CreateDlssFeature(cmd, parameters, feature, width, height, outputWidth, outputHeight, preset);
            if (NVSDK_NGX_FAILED(result) || !feature)
            {
                if (log) log("DLSS feature creation failed: 0x%08X", static_cast<uint32_t>(result));
                feature = nullptr;
                return false;
            }
            return true;
        }

        bool Evaluate(ID3D12GraphicsCommandList* cmd, const UpscaleInputs& in, UpscalerLog log = nullptr)
        {
            if (!feature || !cmd || !in.color || !in.output || !in.depth || !in.motion) return false;

            auto eval = MakeDlssEvaluation(in);
            auto result = NGX_D3D12_EVALUATE_DLSS_EXT(cmd, feature, parameters, &eval);
            if (NVSDK_NGX_FAILED(result))
            {
                if (log) log("DLSS evaluation failed: 0x%08X", static_cast<uint32_t>(result));
                return false;
            }
            return true;
        }

        void Release()
        {
            if (feature)
                NVSDK_NGX_D3D12_ReleaseFeature(feature);
            feature = nullptr;
        }

        void Shutdown()
        {
            Release();
            if (parameters)
                NVSDK_NGX_D3D12_DestroyParameters(parameters);
            parameters = nullptr;
            if (device)
                NVSDK_NGX_D3D12_Shutdown1(device);
            device = nullptr;
        }
    };

    // Game-agnostic DX12 Super Resolution (FSR / DLSS) and Frame Generation
    // (FSR FG) module designed for RenderScene::DX12::Renderer.
    class Upscaler
    {
        ID3D12Device* device = nullptr;

        // FSR / FidelityFX state
        FidelityFxRuntime runtime;
        ffxContext fsrContext = nullptr;
        ffxContext fgContext = nullptr;
        bool fsrAvailable = false;
        bool fgAvailable = false;
        bool generationHdr = false;
        bool upscaleHistoryValid = false;
        FramePreparation preparation;
        RenderDimensions maxUpscaleInput;
        RenderDimensions maxUpscaleOutput;
        RenderDimensions maxGenerationInput;
        RenderDimensions generationOutput;

        DlssRuntime dlss;
        UpscalerBackend activeBackend = UpscalerBackend::None;

        void InitFsr(const std::vector<std::wstring>& searchPaths, UpscalerLog log)
        {
            if (!runtime.Open(searchPaths, log)) return;
            runtime.LoadAdjacentProviders();
            const auto support = QueryFidelityFxSupport(runtime.api, device);
            if (!support.upscale && !support.generate) runtime.Close();
            fsrAvailable = support.upscale;
            fgAvailable = support.generate;
            if (log)
                log("RenderScene::DX12::Upscaler FSR=%u, FSR-FG=%u", unsigned(fsrAvailable), unsigned(fgAvailable));
        }

    public:
        bool HasFsr() const { return fsrAvailable; }
        bool HasDlss() const { return dlss.Available(); }
        bool HasFrameGeneration() const { return fgAvailable; }
        bool FrameGenReady() const { return fgContext != nullptr; }
        // A successful reset dispatch seeds history without producing a new view.
        bool FrameInterpolated() const { return preparation.Interpolated(); }
        void InvalidateUpscaleHistory() { upscaleHistoryValid = false; }
        void InvalidateFrameGenHistory() { preparation = {}; }
        UpscalerBackend ActiveBackend() const { return activeBackend; }

        bool Init(ID3D12Device* d3d, const std::vector<std::wstring>& searchPaths,
                  const std::wstring& dataPath, UpscalerLog log = nullptr,
                  const char* projectId = DefaultNgxProjectId)
        {
            Shutdown();
            if (!d3d) return false;
            device = d3d;
            InitFsr(searchPaths, log);
            std::string message;
            dlss.Init(d3d, searchPaths, dataPath, message, projectId);
            if (log) log("RenderScene::DX12::Upscaler DLSS=%u (%s)", unsigned(dlss.Available()), message.c_str());
            return fsrAvailable || dlss.Available() || fgAvailable;
        }

        bool CreateUpscaler(ID3D12GraphicsCommandList* cmd, UpscalerBackend requested,
                            uint32_t maxRenderW, uint32_t maxRenderH,
                            uint32_t displayW, uint32_t displayH,
                            bool dynamicRes = true, uint32_t dlssPreset = 0, UpscalerLog log = nullptr)
        {
            ReleaseUpscaler();
            if (!device || !maxRenderW || !maxRenderH || !displayW || !displayH) return false;

            UpscalerBackend target = requested;
            if (target == UpscalerBackend::Auto)
                target = dlss.Available() && cmd ? UpscalerBackend::DLSS : (fsrAvailable ? UpscalerBackend::FSR : UpscalerBackend::None);
            if (target == UpscalerBackend::DLSS && !dlss.Available() && fsrAvailable)
                target = UpscalerBackend::FSR;
            if (target == UpscalerBackend::FSR && !fsrAvailable && dlss.Available())
                target = UpscalerBackend::DLSS;

            if (target == UpscalerBackend::DLSS && dlss.Available() && cmd)
            {
                if (dlss.Create(cmd, maxRenderW, maxRenderH, displayW, displayH, dlssPreset, log))
                {
                    maxUpscaleInput = { maxRenderW, maxRenderH };
                    maxUpscaleOutput = { displayW, displayH };
                    activeBackend = UpscalerBackend::DLSS;
                    return true;
                }
                if (requested == UpscalerBackend::Auto && fsrAvailable)
                    target = UpscalerBackend::FSR;
            }

            if (target == UpscalerBackend::FSR && fsrAvailable)
            {
                auto result = CreateFsrUpscaleContext(runtime.api, device, fsrContext, maxRenderW, maxRenderH,
                    displayW, displayH, dynamicRes);
                if (result == FFX_API_RETURN_OK && fsrContext)
                {
                    maxUpscaleInput = { maxRenderW, maxRenderH };
                    maxUpscaleOutput = { displayW, displayH };
                    activeBackend = UpscalerBackend::FSR;
                    return true;
                }
                fsrContext = nullptr;
                if (log) log("RenderScene::DX12::Upscaler FSR create failed: %u", result);
            }

            return false;
        }

        bool Upscale(ID3D12GraphicsCommandList* cmd, UpscaleInputs in, UpscalerLog log = nullptr)
        {
            // A rejected frame breaks the previous-to-current motion chain.
            // Only a successful SDK recording can seed the next frame.
            in.reset = in.reset || !upscaleHistoryValid;
            InvalidateUpscaleHistory();
            if (!maxUpscaleInput.Contains(in.renderWidth, in.renderHeight) ||
                !maxUpscaleOutput.AcceptsOutput(in.displayWidth, in.displayHeight, activeBackend == UpscalerBackend::FSR))
                return false;

            if (activeBackend == UpscalerBackend::DLSS)
            {
                upscaleHistoryValid = dlss.Evaluate(cmd, in, log);
                return upscaleHistoryValid;
            }

            if (!cmd || !in.color || !in.depth || !in.motion || !in.output) return false;
            if (activeBackend == UpscalerBackend::FSR && fsrContext)
            {
                auto dispatch = MakeFsrDispatch(cmd, in);

                auto result = runtime.api.Dispatch(&fsrContext, &dispatch.header);
                if (result != FFX_API_RETURN_OK)
                {
                    if (log) log("RenderScene::DX12::Upscaler FSR dispatch failed: %u", result);
                    return false;
                }
                upscaleHistoryValid = true;
                return true;
            }

            return false;
        }

        bool CreateFrameGen(uint32_t maxRenderW, uint32_t maxRenderH,
                            uint32_t displayW, uint32_t displayH,
                            bool hdr = true, bool eightBit = false, UpscalerLog log = nullptr)
        {
            ReleaseFrameGen();
            if (!device || !fgAvailable || !maxRenderW || !maxRenderH || !displayW || !displayH || (hdr && eightBit))
                return false;

            auto result = CreateFsrFrameGenContext(runtime.api, device, fgContext, maxRenderW, maxRenderH,
                displayW, displayH, hdr, eightBit, false);
            if (result != FFX_API_RETURN_OK || !fgContext)
            {
                fgContext = nullptr;
                if (log) log("RenderScene::DX12::Upscaler FSR-FG create failed: %u", result);
                return false;
            }
            generationHdr = hdr;
            maxGenerationInput = { maxRenderW, maxRenderH };
            generationOutput = { displayW, displayH };
            return true;
        }

        bool PrepareFrameGen(ID3D12GraphicsCommandList* cmd, const FrameGenInputs& in, UpscalerLog log = nullptr)
        {
            preparation.Begin(in.frameId, in.reset);
            if (!cmd || !fgContext || !in.depth || !in.motion ||
                !maxGenerationInput.Contains(in.renderWidth, in.renderHeight))
                return false;

            ffxConfigureDescFrameGeneration cfg{};
            cfg.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
            cfg.frameGenerationEnabled = true;
            cfg.allowAsyncWorkloads = false;
            cfg.flags = static_cast<uint32_t>(FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY);
            cfg.generationRect = { 0, 0, int32_t(generationOutput.width), int32_t(generationOutput.height) };
            cfg.frameID = in.frameId;
            if (in.hudLess)
                cfg.HUDLessColor = ffxApiGetResourceDX12(in.hudLess, FFX_API_RESOURCE_STATE_COMPUTE_READ);
            if (runtime.api.Configure(&fgContext, &cfg.header) != FFX_API_RETURN_OK)
                return false;

            auto prepare = MakeFrameGenPrepare(cmd, in);
            // The interval can force a cut even for consecutive IDs.
            preparation.reset = preparation.reset || prepare.reset;
            prepare.reset = preparation.reset;

            auto result = runtime.api.Dispatch(&fgContext, &prepare.header);
            if (result != FFX_API_RETURN_OK)
            {
                if (log) log("RenderScene::DX12::Upscaler FSR-FG prepare failed: %u", result);
                return false;
            }
            preparation.ready = true;
            return true;
        }

        bool GenerateFrame(ID3D12GraphicsCommandList* cmd, const FrameGenInputs& in, UpscalerLog log = nullptr)
        {
            if (!preparation.Consume(in.frameId, in.reset) || !cmd || !fgContext || !in.presentColor || !in.generatedOutput)
                return false;

            auto dispatch = MakeFrameGenDispatch(cmd, in, generationOutput.width, generationOutput.height, generationHdr);
            dispatch.reset = preparation.reset;

            auto result = runtime.api.Dispatch(&fgContext, &dispatch.header);
            if (result != FFX_API_RETURN_OK)
            {
                if (log) log("RenderScene::DX12::Upscaler FSR-FG dispatch failed: %u", result);
                return false;
            }
            preparation.Finish(true);
            return true;
        }

        void ReleaseUpscaler()
        {
            if (fsrContext) runtime.api.DestroyContext(&fsrContext, nullptr);
            fsrContext = nullptr;
            dlss.Release();
            InvalidateUpscaleHistory();
            maxUpscaleInput = {};
            maxUpscaleOutput = {};
            activeBackend = UpscalerBackend::None;
        }

        void ReleaseFrameGen()
        {
            if (fgContext) runtime.api.DestroyContext(&fgContext, nullptr);
            fgContext = nullptr;
            preparation = {};
            maxGenerationInput = {};
            generationOutput = {};
        }

        void ReleaseContexts()
        {
            ReleaseUpscaler();
            ReleaseFrameGen();
        }

        void Shutdown()
        {
            ReleaseContexts();
            dlss.Shutdown();
            runtime.Close();
            fsrAvailable = false;
            fgAvailable = false;
            device = nullptr;
        }

        ~Upscaler() { Shutdown(); }
    };
}
