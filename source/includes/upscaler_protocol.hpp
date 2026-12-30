#pragma once

// Shared between the game plugin (x86) and GTAIV.EFLC.FusionFix.exe (x64), which runs DXR, DLSS and FSR.
//
// The game creates a file mapping holding UpscalerProtocol::Shared and two auto-reset events, and starts
// the helper with their base name. Every request is: the game writes the parameters and the command,
// signals <name>.Request and waits for <name>.Response. The helper answers each request exactly once.
//
// GPU synchronization uses two D3D12 fences created by the helper, which the game opens on its own queue:
// imported as Vulkan timeline semaphores with DXVK, or opened on the D3D12 device of D3D9on12. The game
// signals WaitValue on the input fence once the inputs are copied into the shared textures, the helper waits
// for it on its queue, runs the upscaler and signals SignalValue on the output fence, which the game waits for
// before copying the output back. One writer each, so each fence only goes up: with a single fence the game's
// next inputs could signal it past a Generate still running on the helper's compute queue, which let the copy
// of the generated frame through early and then took the fence back down. The helper answers Evaluate after
// its GPU work is submitted, so the game never waits on the GPU for a value that nobody will signal.
//
// Under Wine (ConfigureFlags::Wine) the shared textures have no UAV flag, and the game imports them as opaque
// Win32 handles, which every Wine supports. Only textures can be shared: vkd3d-proton gives a buffer an empty
// handle. Wine can't import a D3D12 fence of another process (it crashes the importer), so the game shares two
// Vulkan timeline semaphores of its own instead (ConfigureFlags::GameFence), which the helper opens as its fences.
// Where the helper can't open them (older Proton), it clears GameFence in Flags, and then both sides wait for their
// GPU work on the CPU: the game for its copies before Evaluate, the helper before it answers Evaluate.
//
// Presentation by the helper (ConfigureFlags::HelperPresent, not under Wine): the helper puts a child window of its own over
// the game's window (PresentWindow) and a flip model swap chain on it. Present takes the finished frame (Present, as for
// the frame generation) and shows it from a thread of its own; the game leaves its own Present out and asks for Hide
// when it presents a frame itself: the helper hides its window (ChildWindow), and a Present still queued then does not show it again. With PresentGenerate the helper also generates the frame between the one
// before and this one (HudLess too, FrameId, MaxLuminance and GenerateReset as for Generate) and shows it first, the
// rendered frame PresentDelay of the frame time after it. The helper signals SignalValue on its present fence
// (PresentFenceHandle) once it is done with Present and HudLess, which the game's next copy into them waits for. With
// AmdPacing, AMD's frame generation swap chain generates the frame in its Present and paces both (PresentDelay unused).
//
// Frame generation (ConfigureFlags::FrameGeneration): Evaluate can also prepare FSR frame generation with
// the depth and motion vectors of the frame. Generate then takes the finished frame (Present, the size of the
// output) and writes the frame between it and the previous one into Generated, synchronized like Evaluate.

#include <atomic>
#include <cstdint>
#include <cstddef>
#include "renderer/frame_pacing.hpp"
#include "renderer/caster_motion.hpp"
#include "renderer/trace_startup.hpp"
#include "renderer/scene.hpp"

namespace UpscalerProtocol
{
    constexpr uint32_t Version = 41;

    // Serial zero belongs to the implicit startup request. Events only
    // wake the reader, the serial publishes all fields in the packet.
    constexpr uint32_t NextRequest(uint32_t serial) { return serial == UINT32_MAX ? 1u : serial + 1u; }

    // This host submits generation inputs only with an external upscaler.
    // The FSR interpolation provider can accompany either backend.
    constexpr bool CanOfferFrameGeneration(bool dlss, bool fsr, bool interpolation)
    {
        return interpolation && (dlss || fsr);
    }

    constexpr bool NeedsGenerationReset(uint64_t previous, uint64_t current, bool cut)
    {
        // Unlike the embedded interface, this producer reserves zero for no history.
        return cut || !previous || !RenderScene::ConsecutiveFrames(previous, current);
    }

    // A long wait can split two consecutive scene IDs after the camera
    // clock was sampled. Only a submitted pair advances this clock. A
    // preparation or a retry with a staged back buffer must not rebase it.
    struct GenerationRequests
    {
        uint64_t previous = 0;
        int64_t submitted = 0;

        bool NeedsReset(uint64_t id, bool cut, int64_t now, int64_t frequency) const
        {
            return NeedsGenerationReset(previous,id,cut) ||
                RenderScene::FrameIntervalMs(submitted,now,frequency) == 0.0;
        }

        bool Submit(uint64_t id, bool cut, int64_t now, int64_t frequency)
        {
            const bool reset = NeedsReset(id,cut,now,frequency);
            previous = id;
            submitted = now;
            return reset;
        }
    };

    // With CPU synchronization the game reads the reply before it copies
    // Output. Only a queued GPU wait needs a replacement image on failure.
    enum class EvaluationFallback { Skip, Copy, Scale };

    constexpr EvaluationFallback FailedEvaluationOutput(bool cpuSync, uint32_t width, uint32_t height,
        uint32_t outputWidth, uint32_t outputHeight, bool dynamicAllocation = false)
    {
        if (cpuSync) return EvaluationFallback::Skip;
        if (dynamicAllocation || width != outputWidth || height != outputHeight) return EvaluationFallback::Scale;
        return EvaluationFallback::Copy;
    }

    constexpr uint32_t EnvironmentSide = 256;

    // Host-only state for a read-only shared map. A new capture always
    // replaces the contents, even if a frame number was recycled.
    constexpr bool ReuseEnvironment(uint32_t uploaded, uint32_t capture, float agePlusOne, bool reset)
    {
        return !reset && capture && capture == uploaded &&
            agePlusOne > 1.f && agePlusOne <= float(RenderScene::ScreenGuides::MaxEnvironmentAge + 1u);
    }

    constexpr uint32_t PathLength = 520;

    constexpr const wchar_t* ArgumentName = L"--upscaler";

    enum class Command : uint32_t
    {
        None,
        Configure,      // (re)create the shared textures and the upscaler for Backend, Width x Height to OutputWidth x OutputHeight
        Evaluate,       // upscale one frame
        Generate,       // the frame between the last Present and the one before, after an Evaluate of the same frame
        Shutdown,
        Present,        // ConfigureFlags::HelperPresent: Present to the screen, through the helper's swap chain
        Hide,           // ConfigureFlags::HelperPresent: the game presents itself, the helper's window hidden until the next Present
    };

    // FinishWithoutScene keeps startup protection through pending DXR pipelines and their first GPU completion.
    enum class EvaluateStage : uint32_t
    {
        Pending, Scene, BeginFrame, Lighting, Backend, Submit, Finish, FinishWithoutScene,
        SceneReset, // Replacing the scene epoch can retire thousands of resources.
        BackendWithScreen, SubmitWithScreen // The original list still owns a pending screen acknowledgement.
    };

    // Recording ends before the SDK dispatch. The game can start the next
    // lighting pass at any time up to publication after queue submission.
    constexpr bool ScreenSubmissionPending(EvaluateStage stage)
    {
        using S = EvaluateStage;
        return stage == S::Pending || stage == S::Scene || stage == S::BeginFrame || stage == S::Lighting ||
            stage == S::BackendWithScreen || stage == S::SubmitWithScreen;
    }

    enum class Backend : uint32_t
    {
        None, // Configure with zero flags and dimensions to release resources while keeping the helper available
        DLSS,
        FSR,
        Native, // DXR at scene resolution without an upscaler SDK
    };

    enum class Status : uint32_t
    {
        Pending,
        Ok,
        Failed,
    };

    // Shared textures, the inputs at the render size (Width x Height, or MaxWidth x MaxHeight with dynamic resolution,
    // of which each frame uses the top-left RenderWidth x RenderHeight), the output at OutputWidth x OutputHeight:
    // Color     DXGI_FORMAT_R16G16B16A16_FLOAT  HDR scene
    // Depth     DXGI_FORMAT_R32_FLOAT           standard [0, 1] depth
    // Motion    DXGI_FORMAT_R16G16_FLOAT        previous - current position in texture coordinates, no jitter
    // Reactive  DXGI_FORMAT_R16_FLOAT           0 to 1, how much a pixel should follow the current frame
    // Output    DXGI_FORMAT_R16G16B16A16_FLOAT  written by the upscaler
    // Frame generation or presentation by the helper (Present only) only, at the output size, otherwise their handles are 0; DXGI_FORMAT_B8G8R8A8_UNORM instead with
    // ConfigureFlags::EightBitFrames:
    // Present   DXGI_FORMAT_R16G16B16A16_FLOAT  the finished frame, sRGB encoded or scRGB with HDR output
    // Generated DXGI_FORMAT_R16G16B16A16_FLOAT  written by the frame generation
    // HudLess   DXGI_FORMAT_R16G16B16A16_FLOAT  Present before the HUD was drawn, which tells the HUD apart
    // Optional ray-traced reflection textures at render size (ConfigureFlags::RayTracingReflections):
    // RtNormal     DXGI_FORMAT_B8G8R8A8_UNORM     _DEFERRED_GBUFFER_1_ packed world normals
    // RtSpecular   DXGI_FORMAT_B8G8R8A8_UNORM     _DEFERRED_GBUFFER_2_ specular intensity, gloss, AO
    // RtReflection DXGI_FORMAT_R16G16B16A16_FLOAT (HDR radiance, signed linear view depth)
    // Negative depth keeps the native sky. Its RGB contains only additive light.
    // RtSsr        DXGI_FORMAT_R16G16B16A16_FLOAT half render size SSR guide (alpha = minimum hit confidence per cell)
    // RtGlassReflection DXGI_FORMAT_R16G16B16A16_FLOAT half render size (HDR radiance, linear glass depth; frame stamp at 0,0)
    // RtEnvironment DXGI_FORMAT_R16G16B16A16_FLOAT fixed square paraboloid, RGB and radial depth
    // RtMaterial   DXGI_FORMAT_R16_FLOAT          _STENCIL_BUFFER_ material ID for rough reflections
    // RtDiffuse    DXGI_FORMAT_B8G8R8A8_UNORM     _DEFERRED_GBUFFER_0_ receiver albedo
    // RtGlassSceneColor DXGI_FORMAT_R16G16B16A16_FLOAT lit pre-fog scene shared by SSR and DXR
    enum class Texture : uint32_t
    {
        Color, Depth, Motion, Reactive, Output, Present, Generated, HudLess, RtNormal, RtSpecular,
        RtReflection, RtSsr, RtGlassReflection, RtGlassSceneColor, RtDiffuse, RtWater, RtMaterial, RtEnvironment, Count
    };

    // The inputs the game copies every frame
    constexpr uint32_t InputCount = static_cast<uint32_t>(Texture::Output);

    // The textures of the frame generation, the last ones before ray tracing
    constexpr bool IsFrameGenerationTexture(Texture texture)
    {
        return texture == Texture::Present || texture == Texture::Generated || texture == Texture::HudLess;
    }

    // Optional ray-tracing textures
    constexpr bool IsRayTracingTexture(Texture texture)
    {
        return texture == Texture::RtNormal || texture == Texture::RtSpecular ||
            texture == Texture::RtReflection || texture == Texture::RtSsr ||
            texture == Texture::RtGlassReflection || texture == Texture::RtGlassSceneColor || texture == Texture::RtDiffuse || texture == Texture::RtWater ||
            texture == Texture::RtMaterial || texture == Texture::RtEnvironment;
    }

    constexpr bool IsHalfRenderSize(Texture texture)
    {
        return texture == Texture::RtSsr || texture == Texture::RtGlassReflection;
    }

    // At the output size, the others at the render size
    constexpr bool IsOutputSize(Texture texture)
    {
        return texture == Texture::Output || IsFrameGenerationTexture(texture);
    }

    // One axis of either the shared allocation (maximum render size) or
    // this frame's copy rectangle (active render size).
    constexpr uint32_t TextureDimension(Texture texture, uint32_t render, uint32_t output)
    {
        if (texture == Texture::RtEnvironment) return EnvironmentSide;
        if (IsOutputSize(texture)) return output;
        if (IsHalfRenderSize(texture)) return render > 1u ? render / 2u : 1u;
        return render;
    }

    namespace ConfigureFlags
    {
        constexpr uint32_t EnhancedInputs = 1 << 0; // refine motion and build FSR masks
        constexpr uint32_t Wine = 1 << 1;           // textures without the UAV flag, for opaque handles
        constexpr uint32_t GameFence = 1 << 2;      // the fence handles are the game's semaphores; cleared by the helper if it can't open them
        constexpr uint32_t FrameGeneration = 1 << 3; // FSR frame generation; cleared by the helper if it can't create it
        constexpr uint32_t HighDynamicRange = 1 << 4; // Present is scRGB
        constexpr uint32_t EightBitFrames = 1 << 5;   // the frame generation's textures are B8G8R8A8_UNORM; cleared by the helper if the GPU can't write them
        constexpr uint32_t AsyncGeneration = 1 << 6;  // Generate runs on a compute queue of the helper; cleared if it has none
        constexpr uint32_t HelperPresent = 1 << 7;    // the helper presents the frames, with the frame generation too; cleared if it can't
        constexpr uint32_t AmdPacing = 1 << 8;        // with HelperPresent and the frame generation, AMD's swap chain generates and paces the frames; cleared if it can't
        constexpr uint32_t RayTracingSceneDebug = 1 << 9; // keep the scene active for logging without DXR reflections
        constexpr uint32_t RayTracingReflections = 1 << 10; // DXR reflections traced during Evaluate into RtReflection
        constexpr uint32_t RayTracingDiffuse = 1 << 11; // share the receiver albedo for indirect light
        constexpr uint32_t DynamicResolution = 1u << 12;
        constexpr uint32_t RayTracingWater = 1u << 13; // RGBA16F world normal XY, view depth, SSR confidence
        // Older v40 senders request all three groups by default. Every
        // omitted texture is already optional on both import paths.
        constexpr uint32_t OmitWorldReflections = 1u << 14; // reflection outputs, SSR and environment
        constexpr uint32_t OmitPreFog = 1u << 15;
        constexpr uint32_t OmitMaterial = 1u << 16;
        // Older v40 hosts require a reactive handle even for DLSS without DXR.
        constexpr uint32_t OptionalReactive = 1u << 17;
        // Frame generation uses the helper's own interpolation library beside it; cleared if unavailable.
        constexpr uint32_t OwnInterpolation = 1u << 18;
        // Optional neural rendering pass (DLSSNR-AMD, nvngx.dll_dlssnr.dll); cleared if unavailable.
        constexpr uint32_t NeuralRendering = 1u << 19;
        constexpr uint32_t RayTracingScene = RayTracingSceneDebug | RayTracingReflections;
        constexpr uint32_t RayTargets = RayTracingReflections | RayTracingDiffuse | RayTracingWater |
            OmitWorldReflections | OmitPreFog | OmitMaterial;

        // Reserve for enabled consumers. Water visibility and screen-space
        // coverage vary per frame and must never recreate the SDK contexts.
        constexpr uint32_t RayTargetsFor(uint32_t effects, uint32_t water)
        {
            const auto guides = RenderScene::ScreenGuides::Required(effects, water);
            return RayTracingReflections | (water ? RayTracingWater : 0u) |
                (guides.diffuse ? RayTracingDiffuse : 0u) |
                (effects & RenderScene::ReflectionFlags::Reflections ? 0u : OmitWorldReflections) |
                (guides.preFog ? 0u : OmitPreFog) | (guides.material ? 0u : OmitMaterial);
        }
    }

    constexpr bool MayOmitReactive(Backend backend, uint32_t flags)
    {
        return backend == Backend::DLSS && (flags & ConfigureFlags::OptionalReactive) &&
            !(flags & ConfigureFlags::RayTracingReflections);
    }

    constexpr bool IsOptionalTexture(Texture texture, Backend backend, uint32_t flags)
    {
        return IsFrameGenerationTexture(texture) || IsRayTracingTexture(texture) ||
            (texture == Texture::Reactive && MayOmitReactive(backend, flags));
    }

    // Per-frame metadata in the high bits of Shared::Flags. Configure
    // writes only ConfigureFlags. Older v40 hosts leave this bit clear.
    namespace EvaluateFlags
    {
        constexpr uint32_t PartialMotion = 1u << 31;

        constexpr uint32_t WithMotionCoverage(uint32_t flags, bool partial)
        {
            return partial ? flags | PartialMotion : flags & ~PartialMotion;
        }
    }

    // A reset still runs the SDK and signals completion. The generated
    // image is only consumed by hosts that explicitly display it or by
    // older hosts that zero the whole v40 mapping at startup.
    enum class GenerationOutput : uint32_t { Always = 0, InterpolatedOnly = 1 };

    constexpr bool NeedsGeneratedOutput(GenerationOutput output, bool reset, bool expired = false)
    {
        return (!reset && !expired) || output != GenerationOutput::InterpolatedOnly;
    }

    struct NeuralRenderingParams
    {
        float Intensity = 0.85f;
        int32_t Style = 0;
        float LocalStructure = 1.15f;
        float LocalTone = 1.1f;
        float SkinStructure = 0.45f;
        uint32_t UseAutoMask = 1;
        uint32_t Passes = 1;
        float Scale = 1.0f;
        float HaloGuard = 0.85f;
        uint32_t Interleave = 0;
    };
    static_assert(sizeof(NeuralRenderingParams) == 40);

#pragma pack(push, 8)
    struct Shared
    {
        uint32_t Version;
        uint32_t GameProcessId;

        // Written by the game before starting the helper
        uint32_t AdapterLuidLow;
        int32_t AdapterLuidHigh;
        wchar_t GameDirectory[PathLength];
        wchar_t PluginsDirectory[PathLength];
        wchar_t LogPath[PathLength];

        // Written by the helper, answering the implicit start request
        uint32_t DLSSAvailable;
        uint32_t FSRAvailable;
        uint32_t DXRAvailable;        // DXR 1.1 on the shared adapter
        uint32_t NativeSideOutputs;   // Evaluate request: only reflection textures need copying back
        uint32_t FrameGenerationAvailable;
        uint32_t Prepared; // Evaluate response, FG preparation succeeded
        char Message[512];

        // Request
        Command RequestCommand;
        uint32_t RequestSerial;

        // Configure
        Backend ConfigureBackend;
        uint32_t Width;
        uint32_t Height;
        uint32_t DLSSPreset;          // NVSDK_NGX_DLSS_Hint_Render_Preset, 0 is the default
        uint32_t Flags;               // ConfigureFlags plus per-frame EvaluateFlags during Evaluate
        uint32_t OutputWidth;         // upscaled size, Width x Height or larger
        uint32_t OutputHeight;
        uint32_t HasReactive; // per-frame, independent of context creation
        // Dynamic resolution (ConfigureFlags::DynamicResolution, FSR): the shared inputs and the upscaler are made at
        // MaxWidth x MaxHeight, and each frame is rendered at RenderWidth x RenderHeight (no larger), which Evaluate
        // carries and the upscaler reads as the top-left part of the inputs. Without the flag the render size is
        // Width x Height and these four are ignored.
        uint32_t MaxWidth;
        uint32_t MaxHeight;
        uint32_t RenderWidth;         // Evaluate: this frame's render size
        uint32_t RenderHeight;

        // Evaluate
        uint64_t WaitValue;           // signalled by the game when the inputs are ready
        uint64_t SignalValue;         // signalled by the helper when the output is ready
        float JitterX;                // pixels, direction the rendered content moved (y down)
        float JitterY;
        float MotionScaleX;           // converts motion vectors to pixels
        float MotionScaleY;
        float CameraNear;
        float CameraFar;
        float CameraFovY;             // radians
        float FrameTimeMs;
        float Sharpness;
        uint32_t Reset;
        // World space, for the frame generation
        float CameraPosition[3];
        float CameraUp[3];
        float CameraRight[3];
        float CameraForward[3];
        uint64_t FrameId;             // +1 every frame, anything else resets the frame generation
        uint32_t HudLess;             // Prepare generation only for a planned pre-HUD capture

        // Generate (WaitValue and SignalValue as for Evaluate)
        float MaxLuminance;           // nits, HDR output
        uint32_t GenerateReset;       // Evaluate and Generate return their effective resets, including late cuts.
        GenerationOutput GenerateOutput; // Generate only, in the v40 padding before PresentWindow

        // Presentation by the helper. Configure: the game's window; answer: the helper's child window over it and its
        // present fence, duplicated into the game.
        uint64_t PresentWindow;
        uint64_t ChildWindow;
        uint64_t PresentFenceHandle;
        // Present (WaitValue on the input fence; SignalValue on the present fence once Present and HudLess are copied out)
        uint32_t SyncInterval;        // 0: no wait for the vertical blank, torn where the display allows it
        uint32_t PresentGenerate;     // the generated frame first
        float PresentDelay;           // of the frame time, from the generated frame to the rendered one
        uint32_t GenerationAccepted; // Present accepted interpolation or a history reset

        // Response
        uint32_t ResponseSerial;
        Status ResponseStatus;

        // Configure results, handles already duplicated into the game process
        uint64_t TextureHandles[static_cast<size_t>(Texture::Count)];
        uint64_t TextureSizes[static_cast<size_t>(Texture::Count)];
        // The helper's fences; with GameFence, the game's semaphores duplicated into the helper
        uint64_t InputFenceHandle;    // signalled by the game: WaitValue
        uint64_t OutputFenceHandle;   // signalled by the helper: SignalValue
        uint32_t HasRtMaterial;       // Evaluate: a matching material ID buffer was copied
        volatile EvaluateStage Progress;
        float Environment[8]; // capture centre + age in frames plus one (zero absent), projected XY basis
        uint64_t TimingFrameId; // Evaluate and matching manual generation. Zero skips diagnostic markers.
        RenderScene::TraceStartup Trace;
        // Startup response for the adapter opened by LUID. Zero if unavailable.
        uint64_t LocalBudgetBytes;
        RenderScene::CasterMotion Caster; // Evaluate, independent of the DXR scene
        NeuralRenderingParams NeuralRendering; // Configure + Evaluate, hot-reloadable controls

        void PublishRequest(Command command, uint32_t serial)
        {
            Progress = EvaluateStage::Pending;
            RequestCommand = command;
            std::atomic_ref(RequestSerial).store(serial, std::memory_order_release);
        }

        uint32_t ReadRequest()
        {
            return std::atomic_ref(RequestSerial).load(std::memory_order_acquire);
        }

        void PublishResponse(Status status, uint32_t serial)
        {
            ResponseStatus = status;
            std::atomic_ref(ResponseSerial).store(serial, std::memory_order_release);
        }

        uint32_t ReadResponse()
        {
            return std::atomic_ref(ResponseSerial).load(std::memory_order_acquire);
        }

        Status ResponseFor(uint32_t serial)
        {
            return ReadResponse() == serial ? ResponseStatus : Status::Pending;
        }
    };
#pragma pack(pop)

    static_assert(std::atomic_ref<uint32_t>::is_always_lock_free);
    static_assert(offsetof(Shared, RequestSerial) % std::atomic_ref<uint32_t>::required_alignment == 0);
    static_assert(offsetof(Shared, ResponseSerial) % std::atomic_ref<uint32_t>::required_alignment == 0);
    static_assert(sizeof(wchar_t) == 2);
    static_assert(offsetof(Shared, WaitValue) % 8 == 0);
    static_assert(offsetof(Shared, GenerateOutput) == 3852);
    static_assert(offsetof(Shared, PresentWindow) == 3856);
    static_assert(offsetof(Shared, TextureHandles) % 8 == 0);
    static_assert(offsetof(Shared, Progress) == 4212);
    static_assert(offsetof(Shared, TimingFrameId) == 4248);
    static_assert(offsetof(Shared, Trace) == 4256);
    static_assert(offsetof(Shared, LocalBudgetBytes) == 4264);
    static_assert(offsetof(Shared, Caster) == 4272);
    static_assert(offsetof(Shared, NeuralRendering) == 4352);
    static_assert(sizeof(Shared) == 4392, "The layout must be identical in the x86 and x64 builds");

    inline const wchar_t* MappingSuffix = L".Mapping";
    inline const wchar_t* RequestSuffix = L".Request";
    inline const wchar_t* ResponseSuffix = L".Response";
}
