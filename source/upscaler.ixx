module;

#include <common.hxx>
#include <atomic>
#include <algorithm>
#include <iterator>
#include <utility>
#include <vector>
#include <cstdarg>
#include <cstdio>
#include <d3d12.h>
#include <d3d9on12.h>
#include <dxvk_interop.hpp>
#include <upscaler_protocol.hpp>
#include <frame_clock.hpp>
#include <upscaler_copy.hpp>
#include <d3d12_fence.hpp>
#include <renderer/dxr_retry.hpp>
#include <raytracing_scene_protocol.hpp>

#include "FusionLog.hpp"

export module upscaler;

import common;
import comvars;
import cpuscopes;

namespace Protocol = UpscalerProtocol;

export namespace Upscaler
{
    // UpscalerTimingLog in [DEBUG]: the render thread's time on the CPU in the parts of the exchange with the helper
    // and of the frame generation, every 300 upscaled frames in GTAIV.EFLC.FusionFix.Upscaler.log
    enum class TimingPart : int
    {
        Flush,                  // DXVK's FlushRenderingCommands, which waits for DXVK's command stream thread
        Submit,                 // our submissions to DXVK's queue, LockSubmissionQueue waiting for DXVK's pending ones
        Images,                 // the game's textures looked up (DXVK) or unwrapped (D3D9on12)
        CpuWait,                // synchronous helper reply (Wine without the game's semaphore)
        FenceWait,              // GPU completion before recycling a transfer slot
        Collect,                // the helper's answer to the request before
        Evaluate,               // all of Evaluate
        Generate,               // all of Generate
        FrameGenerationEnd,     // the frame generation at the end of the frame, Generate included
        InputCopies, OutputCopies,
        FrameGenerationPresent, // a frame presented inside the next frame, the generated one taken from the helper first
        Count
    };

    // A GPU section for the PostFx profiler (begin, then end), when it is set
    enum class ProfilePart : int
    {
        Reactive,               // FSR's reactive mask
        Upscale,                // DLSS or FSR with the copies to and from the helper, and the wait for it
        FrameGeneration,        // all of the frame generation at the end of the frame, around the three below
        FrameGenerationCopies,  // the finished frame and the one before the HUD made ready for the helper
        FrameGenerationGenerate, // the generation with the copies to and from the helper, and the wait for it
        FrameGenerationShow,    // the generated frame sharpened or copied into the back buffer
        FrameGenerationPresent, // a frame presented inside the next frame, the generated one taken from the helper first
    };
    inline void (*Profile)(IDirect3DDevice9* device, ProfilePart part, bool begin) = nullptr;

    // Publishes the optional DXR scene on the render thread after the previous helper request completes.
    using ScenePublisher = RenderScene::ScenePublication (*)(uint32_t helperGeneration, bool sceneActive,
        uint64_t localBudgetBytes, bool exactCounts);
    void SetRayTracingScenePublisher(ScenePublisher publish, bool debugSceneLog);

    // Callbacks bridging PostFx, Temporal, and RayTracingScene without introducing module cycles.
    inline std::atomic<uint32_t> RayReflectionView{0};
    inline std::atomic<uint32_t> RayGpuUs{0};
    inline constexpr uint32_t EnvironmentSide = UpscalerProtocol::EnvironmentSide;
    struct RayTracingTargets
    {
        uint32_t RequestedFeatures = 0; // allocation policy before checking this frame's destinations
        uint32_t FeatureFlags = 0;
        uint32_t WaterFlags = 0;
        float WaterIntensity = 1.0f;
        float WaterWind = 0.0f;
        float WaterLevel = 0.0f;
        IDirect3DTexture9* Water = nullptr;
        float ScreenGIRange = 0, ScreenGIRayLength = 0, ScreenGIIntensity = 0;
        float SceneFogDensity = 0, AerialExtinction = 0, VolumeLightBoost = 0, CloudCover = 0;
        IDirect3DTexture9* Diffuse = nullptr;
        IDirect3DTexture9* Normal = nullptr;
        IDirect3DTexture9* Specular = nullptr;
        IDirect3DTexture9* MaterialId = nullptr;
        IDirect3DTexture9* Reflection = nullptr;
        IDirect3DTexture9* GlassReflection = nullptr;
        IDirect3DTexture9* GlassSceneColor = nullptr;
        IDirect3DTexture9* Ssr = nullptr;
        IDirect3DTexture9* Environment = nullptr;
        uint32_t EnvironmentFrame = 0;
        float EnvironmentView[8]{};
        float SunDirection[3]{ 0.0f, 0.0f, 1.0f };
        float SunIntensity = 0.0f;
        RayTracingSceneProtocol::PaintLighting Paint{};
        float AmbientWeights[3]{};
        void (*BuildFogCloud)(RayTracingSceneProtocol::FrameData&) = nullptr;
        float SunColor[3]{ 1.0f, 0.96f, 0.9f };
        float SkyZenithColor[3]{ 0.12f, 0.24f, 0.48f };
        float SkyHorizonColor[3]{ 0.35f, 0.48f, 0.65f };
        float AmbientColor[3]{ 0.14f, 0.15f, 0.17f };
        float GlossCutoff = 0.05f;
        float Wetness = 0.0f;
        float GlassRoughness = 0.12f;
        float FullRoughness = 0.45f;
        float SceneRadius = 200.0f;
        bool Enabled = false;
        bool FastChecker = true;
    };
    inline bool (*QueryRayTracingTargets)(RayTracingTargets& out) = nullptr;
    inline bool (*ObserveRayTracingLight)(const rage::CLightSource&, float twinSpacing) = nullptr;
    inline void (*SetRayTracingFrame)(const RayTracingSceneProtocol::FrameData& frame, float sceneRadius, bool waterGuide, float waterLevel) = nullptr;
    // Inspect the packet after publication, including motion-only updates.
    inline bool (*RayTracingOpticsVisible)() = nullptr;
    inline uint32_t (*ConfirmedScreenEffects)(uint32_t frame) = nullptr;
    inline bool (*IsRayTracingReady)() = nullptr;
    inline bool (*RayTracingRequested)() = nullptr;
    inline void (*NotifyRayTracingEvaluated)(bool valid, uint32_t frame) = nullptr;
}

namespace
{
    namespace Timing
    {
        constexpr size_t Parts = static_cast<size_t>(Upscaler::TimingPart::Count);
        constexpr const char* Names[] =
        {
            "DXVK FlushRenderingCommands",
            "submissions to DXVK's queue",
            "game textures looked up / unwrapped",
            "synchronous helper response",
            "GPU transfer fence wait",
            "the helper's answer to the request before",
            "Evaluate, all of it",
            "Generate, all of it",
            "frame generation at the frame's end, all of it",
            "submit input copies (CPU, including flush)",
            "submit output copies (CPU)",
            "frames presented inside the next frame",
        };
        static_assert(std::size(Names) == Parts);
        constexpr uint32_t Frames = 300;

        bool enabled = false;
        bool profileCamera = false;
        uint64_t exchange = 0;
        int64_t flushBegin = 0, flushEnd = 0;
        inline thread_local uint64_t pendingPresent = 0;
        double sums[Parts]{};
        double maxima[Parts]{};
        uint32_t calls[Parts]{};
        uint32_t frames = 0;
        double frameSum = 0.0;
        double frameMax = 0.0;
        double intervals[Frames]{};
        int64_t lastFrame = 0;

        int64_t Now()
        {
            return Win32FrameClock::Now().QuadPart;
        }

        double Ms(int64_t ticks)
        {
            return Win32FrameClock::Milliseconds(ticks);
        }

        void Reset()
        {
            std::fill(std::begin(sums), std::end(sums), 0.0);
            std::fill(std::begin(maxima), std::end(maxima), 0.0);
            std::fill(std::begin(calls), std::end(calls), 0u);
            frames = 0;
            frameSum = frameMax = 0.0;
        }

        int64_t Start()
        {
            return (enabled || CpuScopes::bOn.load(std::memory_order_relaxed)) ? Now() : 0;
        }

        void Add(Upscaler::TimingPart part, int64_t start)
        {
            if (!start) return;
            const auto i = static_cast<size_t>(part);
            const auto ticks = Now() - start;
            // Share the counter reads with the optional rolling log. The
            // CPU profiler needs neither that log nor GPU timestamp queries.
            if (CpuScopes::bOn.load(std::memory_order_relaxed))
            {
                static const CpuScopes::Id scopes[]{
                    CpuScopes::Id("Upscaler.Flush"), CpuScopes::Id("Upscaler.QueueSubmit"),
                    CpuScopes::Id("Upscaler.Images"), CpuScopes::Id("Upscaler.HelperSync"),
                    CpuScopes::Id("Upscaler.FenceWait"), CpuScopes::Id("Upscaler.CollectPending"),
                    CpuScopes::Id("Upscaler.Evaluate"), CpuScopes::Id("Upscaler.Generate"),
                    CpuScopes::Id("Upscaler.FrameGenerationEnd"), CpuScopes::Id("Upscaler.InputCopies"),
                    CpuScopes::Id("Upscaler.OutputCopies"), CpuScopes::Id("Upscaler.FrameGenerationPresent")
                };
                static_assert(std::size(scopes) == Parts);
                if (scopes[i].index >= 0) CpuScopes::Add(scopes[i].index,ticks);
            }
            if (!enabled) return;
            const auto ms = Ms(ticks);
            sums[i] += ms;
            maxima[i] = std::max(maxima[i], ms);
            ++calls[i];
        }

        // Render thread, once a frame at Evaluate: the time since the last one is the frame's
        void NextFrame()
        {
            if (!enabled)
            {
                lastFrame = 0;
                return;
            }
            auto now = Now();
            if (lastFrame)
            {
                auto frame = Ms(now - lastFrame);
                if (frame > 0.0)
                {
                    intervals[frames] = frame;
                    frameSum += frame;
                    frameMax = std::max(frameMax, frame);
                    ++frames;
                }
            }
            lastFrame = now;
            if (frames < Frames)
                return;

            {
                FusionLog::Block log("Upscaler", "Timing");
                std::sort(intervals, intervals + frames);
                log.Printf("Rendered frame interval p95 %.2f ms, p99 %.2f ms (including stalls)\n",
                    intervals[(frames * 95 - 1) / 100], intervals[(frames * 99 - 1) / 100]);
                log.Printf("Render thread, CPU milliseconds over %u frames: frame %.2f on average, %.2f at most\n", frames, frameSum / frames, frameMax);
                log.Printf("  %-48s %8s %8s %8s %6s\n", "", "a frame", "a call", "at most", "calls");
                for (size_t i = 0; i < Parts; ++i)
                    if (calls[i])
                        log.Printf("  %-48s %8.3f %8.3f %8.3f %6u\n", Names[i], sums[i] / frames, sums[i] / calls[i], maxima[i], calls[i]);
            }
            Reset();
        }

        struct Scope
        {
            Upscaler::TimingPart part;
            int64_t start;
            explicit Scope(Upscaler::TimingPart part) : part(part), start(Start()) {}
            ~Scope() { Add(part, start); }
        };
    }
}

// NVIDIA DLSS and AMD FSR, run by GTAIV.EFLC.FusionFix.exe (x64) next to the plugin.
//
// The helper creates shared D3D12 textures and a shared fence. The plugin copies the frame's color, depth,
// motion vectors and reactive mask into them on the GPU, the helper waits for that on its queue, runs the
// upscaler and signals the fence, and the plugin copies the result back, all without the CPU waiting for
// the GPU. The copies run where the game renders:
// - DXVK: the shared textures and the fence are imported into DXVK's Vulkan device, the copies are
//   submitted to DXVK's queue. Under Wine (Proton) the textures are imported as opaque handles and both
//   sides wait for their GPU work on the CPU: Wine crashes importing a D3D12 fence of another process, and
//   older Proton can't import D3D12 resource handles.
// - D3D9on12 (Graphics API "DirectX 12"): the shared textures and the fence are opened on the D3D12 device
//   of D3D9on12, the game's textures are unwrapped to their D3D12 resources and copied on a queue of the
//   plugin.

namespace
{
    constexpr size_t TextureCount = static_cast<size_t>(Protocol::Texture::Count);

    // A DXVK presentation input can also be the swap chain's back buffer.
    using Inputs = std::array<IDirect3DResource9*, TextureCount>;
    using Textures = std::array<IDirect3DTexture9*, TextureCount>;

    // Identify game targets that can be retired independently. Keeping
    // COM references here would prevent D3D9 from resetting its default pool.
    struct TrackedCopies
    {
        // Preserve every submitted input, including optional screen guides
        // and G-buffer aliases that a dynamic resize can retire.
        Inputs targets{};

        static TrackedCopies From(const Inputs& inputs) { return { inputs }; }

        static TrackedCopies From(const Textures& outputs)
        {
            using T = Protocol::Texture;
            // Native lighting can also write back to the filtered scene before local TAA.
            return { { outputs[size_t(T::Output)], outputs[size_t(T::Generated)],
                       outputs[size_t(T::RtReflection)], outputs[size_t(T::RtGlassReflection)] } };
        }

        bool Uses(IDirect3DResource9* texture) const
        {
            for (auto* target : targets)
                if (target == texture) return true;
            return false;
        }
    };

    // Determine the required result before the bridge drops invalid optional destinations.
    size_t RequiredOutput(const Textures& outputs)
    {
        using T = Protocol::Texture;
        if (outputs[size_t(T::Output)]) return size_t(T::Output);
        if (outputs[size_t(T::Generated)]) return size_t(T::Generated);
        return size_t(T::RtReflection);
    }

    // The helper duplicated its handles into this process, they are closed once imported or not
    void CloseSharedHandles(Protocol::Shared& shared, bool localFences = true)
    {
        for (auto& handle : shared.TextureHandles)
        {
            if (handle)
                CloseHandle(reinterpret_cast<HANDLE>(handle));
            handle = 0;
        }
        // A Wine helper can exit before it consumes the game-exported
        // semaphores. Those values belong to the other process.
        if (!localFences) return;
        for (auto handle : { &shared.InputFenceHandle, &shared.OutputFenceHandle, &shared.PresentFenceHandle })
        {
            if (*handle)
                CloseHandle(reinterpret_cast<HANDLE>(*handle));
            *handle = 0;
        }
    }

    // GTAIV.EFLC.FusionFix.Upscaler.log next to the plugin (FusionLog, Upscaler.Game): what the game side did
    // with the helper, the first time each thing fails (the helper, another process, writes
    // GTAIV.EFLC.FusionFix.UpscalerHelper.log in the same format)
    void Log(const char* format, ...)
    {
        va_list args;
        va_start(args, format);
        FusionLog::WriteV("Upscaler", "Game", format, args);
        va_end(args);
    }

    // Logs a failure the first few times it happens
    bool Report(uint32_t& count)
    {
        return count++ < 3;
    }

    bool IsWine()
    {
        auto ntdll = GetModuleHandleW(L"ntdll.dll");
        return (ntdll && GetProcAddress(ntdll, "wine_get_version")) || GetModuleHandleW(L"winevulkan.dll");
    }

    uint32_t AdapterVendor(IDirect3DDevice9* device)
    {
        uint32_t vendor = 0;
        IDirect3D9* d3d = nullptr;
        if (SUCCEEDED(device->GetDirect3D(&d3d)) && d3d)
        {
            D3DDEVICE_CREATION_PARAMETERS parameters{};
            D3DADAPTER_IDENTIFIER9 identifier{};
            if (SUCCEEDED(device->GetCreationParameters(&parameters)) && SUCCEEDED(d3d->GetAdapterIdentifier(parameters.AdapterOrdinal, 0, &identifier)))
                vendor = identifier.VendorId;
            d3d->Release();
        }
        return vendor;
    }

    // Exchange of the frames between the game's renderer and the shared textures
    class Bridge
    {
    public:
        LUID luid{};
        uint32_t vendorId = 0;
        uint32_t width = 0;           // render size of the inputs
        uint32_t height = 0;
        uint32_t outputWidth = 0;
        uint32_t outputHeight = 0;
        bool frameGeneration = false; // Present and Generated were imported
        bool eightBitFrames = false;  // ConfigureFlags::EightBitFrames: the frame generation's textures are B8G8R8A8
        bool wine = false;            // ConfigureFlags::Wine
        bool gameFence = false;       // Wine: the helper opened the game's semaphores, else both sides wait on the CPU

        virtual ~Bridge() = default;
        // Wine: semaphores of the game for the helper's fences, their handles duplicated into the helper. Before Configure.
        virtual bool PrepareGameFence(Protocol::Shared& shared, HANDLE helperProcess) { return false; }
        // Opens the shared textures and the fence of a configuration, and closes their handles
        virtual bool Import(Protocol::Shared& shared, uint32_t w, uint32_t h, uint32_t ow, uint32_t oh) = 0;
        bool WaitOnCpu() const { return wine && !gameFence; }
        // Null checks all work before releasing imports. A specific frame
        // target can retire while unrelated scene copies are still running.
        virtual bool CopiesComplete(IDirect3DResource9* targetTexture = nullptr) = 0;
        // Nonblocking. Reconfiguration must not overwrite live imports.
        virtual bool ReleaseImports() = 0;
        // Game textures -> shared textures, then the input fence reaches signalValue. Null inputs are skipped, a texture
        // given twice is copied from once into both. waitValue: of the present fence, the helper done with the textures
        // before (the frame it presented); 0 for none. activeW/activeH: the render size of this frame's inputs, copied
        // into the top-left of the (possibly larger) shared textures; 0 keeps the configured size.
        virtual bool SubmitInputs(const Inputs& inputs, uint64_t signalValue, uint64_t waitValue = 0, uint32_t activeW = 0, uint32_t activeH = 0) = 0;
        // Output, Generated or reflection-only textures are copied after waitValue. afterInputs: right after
        // SubmitInputs, with no D3D9 call in between, so the game's work has reached the queue already.
        virtual bool SubmitOutputs(Textures& outputs, uint64_t waitValue, bool afterInputs) = 0;

        uint32_t Width(size_t index) const
        {
            return Protocol::TextureDimension(static_cast<Protocol::Texture>(index),width,outputWidth);
        }
        uint32_t Height(size_t index) const
        {
            return Protocol::TextureDimension(static_cast<Protocol::Texture>(index),height,outputHeight);
        }
        // The helper won't signal value on the output and present fences any more: the GPU work that waits for it is let go
        // from the CPU
        virtual void SignalFromCpu(uint64_t value) = 0;
    };
    struct Vulkan
    {
        PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;
        PFN_vkGetDeviceProcAddr vkGetDeviceProcAddr = nullptr;
        PFN_vkGetPhysicalDeviceProperties2 vkGetPhysicalDeviceProperties2 = nullptr;
        PFN_vkGetPhysicalDeviceMemoryProperties vkGetPhysicalDeviceMemoryProperties = nullptr;
        PFN_vkGetPhysicalDeviceQueueFamilyProperties vkGetPhysicalDeviceQueueFamilyProperties = nullptr;
        PFN_vkCreateQueryPool vkCreateQueryPool = nullptr;
        PFN_vkDestroyQueryPool vkDestroyQueryPool = nullptr;
        PFN_vkCmdResetQueryPool vkCmdResetQueryPool = nullptr;
        PFN_vkCmdWriteTimestamp vkCmdWriteTimestamp = nullptr;
        PFN_vkGetQueryPoolResults vkGetQueryPoolResults = nullptr;
#ifdef VK_EXT_calibrated_timestamps
        PFN_vkGetCalibratedTimestampsEXT vkGetCalibratedTimestampsEXT = nullptr;
        PFN_vkGetPhysicalDeviceCalibrateableTimeDomainsEXT vkGetPhysicalDeviceCalibrateableTimeDomainsEXT = nullptr;
#endif
        PFN_vkCreateImage vkCreateImage = nullptr;
        PFN_vkDestroyImage vkDestroyImage = nullptr;
        PFN_vkGetImageMemoryRequirements vkGetImageMemoryRequirements = nullptr;
        PFN_vkAllocateMemory vkAllocateMemory = nullptr;
        PFN_vkFreeMemory vkFreeMemory = nullptr;
        PFN_vkBindImageMemory vkBindImageMemory = nullptr;
        PFN_vkGetMemoryWin32HandlePropertiesKHR vkGetMemoryWin32HandlePropertiesKHR = nullptr;
        PFN_vkCreateSemaphore vkCreateSemaphore = nullptr;
        PFN_vkDestroySemaphore vkDestroySemaphore = nullptr;
        PFN_vkImportSemaphoreWin32HandleKHR vkImportSemaphoreWin32HandleKHR = nullptr;
        PFN_vkGetSemaphoreWin32HandleKHR vkGetSemaphoreWin32HandleKHR = nullptr;   // optional, for the game's semaphore under Wine
        PFN_vkSignalSemaphore vkSignalSemaphore = nullptr;                         // optional, when the helper is gone
        PFN_vkGetSemaphoreCounterValue vkGetSemaphoreCounterValue = nullptr;
        PFN_vkCreateCommandPool vkCreateCommandPool = nullptr;
        PFN_vkAllocateCommandBuffers vkAllocateCommandBuffers = nullptr;
        PFN_vkBeginCommandBuffer vkBeginCommandBuffer = nullptr;
        PFN_vkEndCommandBuffer vkEndCommandBuffer = nullptr;
        PFN_vkResetCommandBuffer vkResetCommandBuffer = nullptr;
        PFN_vkCmdPipelineBarrier vkCmdPipelineBarrier = nullptr;
        PFN_vkCmdCopyImage vkCmdCopyImage = nullptr;
        PFN_vkQueueSubmit vkQueueSubmit = nullptr;
        PFN_vkCreateFence vkCreateFence = nullptr;
        PFN_vkWaitForFences vkWaitForFences = nullptr;
        PFN_vkResetFences vkResetFences = nullptr;

        bool Load(VkInstance instance, VkDevice device)
        {
            HMODULE loader = GetModuleHandleW(L"vulkan-1.dll");
            if (!loader)
                loader = GetModuleHandleW(L"winevulkan.dll");
            if (!loader)
                return false;

            vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(loader, "vkGetInstanceProcAddr"));
            if (!vkGetInstanceProcAddr)
                return false;

#define LOAD_INSTANCE(name) name = reinterpret_cast<PFN_##name>(vkGetInstanceProcAddr(instance, #name))
#define LOAD_DEVICE(name) name = reinterpret_cast<PFN_##name>(vkGetDeviceProcAddr(device, #name))
            LOAD_INSTANCE(vkGetDeviceProcAddr);
            LOAD_INSTANCE(vkGetPhysicalDeviceProperties2);
            LOAD_INSTANCE(vkGetPhysicalDeviceMemoryProperties);
            if (!vkGetDeviceProcAddr || !vkGetPhysicalDeviceProperties2 || !vkGetPhysicalDeviceMemoryProperties)
                return false;

            LOAD_DEVICE(vkCreateImage);
            LOAD_DEVICE(vkDestroyImage);
            LOAD_DEVICE(vkGetImageMemoryRequirements);
            LOAD_DEVICE(vkAllocateMemory);
            LOAD_DEVICE(vkFreeMemory);
            LOAD_DEVICE(vkBindImageMemory);
            LOAD_DEVICE(vkGetMemoryWin32HandlePropertiesKHR);
            LOAD_DEVICE(vkCreateSemaphore);
            LOAD_DEVICE(vkDestroySemaphore);
            LOAD_DEVICE(vkImportSemaphoreWin32HandleKHR);
            LOAD_DEVICE(vkGetSemaphoreWin32HandleKHR);
            LOAD_DEVICE(vkSignalSemaphore);
            LOAD_DEVICE(vkGetSemaphoreCounterValue);
            LOAD_DEVICE(vkCreateCommandPool);
            LOAD_DEVICE(vkAllocateCommandBuffers);
            LOAD_DEVICE(vkBeginCommandBuffer);
            LOAD_DEVICE(vkEndCommandBuffer);
            LOAD_DEVICE(vkResetCommandBuffer);
            LOAD_DEVICE(vkCmdPipelineBarrier);
            LOAD_DEVICE(vkCmdCopyImage);
            LOAD_INSTANCE(vkGetPhysicalDeviceQueueFamilyProperties);
            LOAD_DEVICE(vkCreateQueryPool);
            LOAD_DEVICE(vkDestroyQueryPool);
            LOAD_DEVICE(vkCmdResetQueryPool);
            LOAD_DEVICE(vkCmdWriteTimestamp);
            LOAD_DEVICE(vkGetQueryPoolResults);
#ifdef VK_EXT_calibrated_timestamps
            LOAD_INSTANCE(vkGetPhysicalDeviceCalibrateableTimeDomainsEXT);
            LOAD_DEVICE(vkGetCalibratedTimestampsEXT);
#endif
            LOAD_DEVICE(vkQueueSubmit);
            LOAD_DEVICE(vkCreateFence);
            LOAD_DEVICE(vkWaitForFences);
            LOAD_DEVICE(vkResetFences);
#undef LOAD_INSTANCE
#undef LOAD_DEVICE

            // The external memory and semaphore functions only exist when DXVK enabled the extensions
            return vkCreateImage && vkDestroyImage && vkGetImageMemoryRequirements && vkAllocateMemory && vkFreeMemory && vkBindImageMemory &&
                vkGetMemoryWin32HandlePropertiesKHR && vkCreateSemaphore && vkDestroySemaphore && vkImportSemaphoreWin32HandleKHR &&
                vkCreateCommandPool && vkAllocateCommandBuffers && vkBeginCommandBuffer && vkEndCommandBuffer && vkResetCommandBuffer &&
                vkCmdPipelineBarrier && vkCmdCopyImage && vkQueueSubmit && vkCreateFence && vkWaitForFences && vkResetFences;
        }
    };

    struct GameImage
    {
        VkImage image = VK_NULL_HANDLE;
        VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkFormat format = VK_FORMAT_UNDEFINED;
        VkExtent3D extent{};
        VkImageUsageFlags usage = 0;
        VkSampleCountFlagBits samples{};
    };

    bool GetGameImage(IDirect3DResource9* texture, GameImage& out)
    {
        if (!texture)
            return false;

        ID3D9VkInteropTexture* interop = nullptr;
        if (FAILED(texture->QueryInterface(__uuidof(ID3D9VkInteropTexture), reinterpret_cast<void**>(&interop))) || !interop)
            return false;

        VkImageCreateInfo info{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        auto hr = interop->GetVulkanImageInfo(&out.image, &out.layout, &info);
        interop->Release();
        out.format = info.format;
        out.extent = info.extent;
        out.usage = info.usage;
        out.samples = info.samples;
        return SUCCEEDED(hr) && out.image != VK_NULL_HANDLE && info.imageType == VK_IMAGE_TYPE_2D &&
            out.layout != VK_IMAGE_LAYOUT_UNDEFINED && out.layout != VK_IMAGE_LAYOUT_PREINITIALIZED;
    }

    VkImageMemoryBarrier ImageBarrier(VkImage image, VkImageLayout oldLayout, VkImageLayout newLayout, VkAccessFlags srcAccess, VkAccessFlags dstAccess,
        uint32_t srcQueueFamily = VK_QUEUE_FAMILY_IGNORED, uint32_t dstQueueFamily = VK_QUEUE_FAMILY_IGNORED)
    {
        VkImageMemoryBarrier barrier{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        barrier.srcAccessMask = srcAccess;
        barrier.dstAccessMask = dstAccess;
        barrier.oldLayout = oldLayout;
        barrier.newLayout = newLayout;
        barrier.srcQueueFamilyIndex = srcQueueFamily;
        barrier.dstQueueFamilyIndex = dstQueueFamily;
        barrier.image = image;
        barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        return barrier;
    }

    VkImageCopy FullCopy(uint32_t width, uint32_t height)
    {
        VkImageCopy copy{};
        copy.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        copy.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        copy.extent = { width, height, 1 };
        return copy;
    }

    // ---------------------------------------------------------------------------------------------
    // DXVK

    class DXVKBridge : public Bridge
    {
    public:
        ID3D9VkInteropDevice* interop = nullptr;
        VkInstance instance = VK_NULL_HANDLE;
        VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
        VkDevice device = VK_NULL_HANDLE;
        VkQueue queue = VK_NULL_HANDLE;
        uint32_t queueFamily = 0;
        Vulkan vk;
        std::atomic<bool> deviceLost = false;
        uint32_t copyFailures = 0;
        bool directPresent = false;

        VkQueryPool copyQueries = VK_NULL_HANDLE;
        double timestampMs = 0;
        uint64_t timestampMask = 0;
        // Preserve the numeric directions used by the camera trace.
        enum CopyKind : uint32_t { SceneInputs, SceneOutputs, PresentInputs, GeneratedOutput, CopyKinds };
        static constexpr const char* CopyNames[] = { "scene inputs", "scene outputs", "presentation inputs", "generated output" };
        static_assert(std::size(CopyNames) == CopyKinds);
        double copyMs[CopyKinds]{};
        uint32_t copyCount[CopyKinds]{};
        VkCommandPool pool = VK_NULL_HANDLE;
        struct Slot
        {
            // The fence protects one submission regardless of copy direction.
            VkCommandBuffer command = VK_NULL_HANDLE;
            VkFence fence = VK_NULL_HANDLE;
            CopyKind direction = SceneInputs;
            uint32_t query = 0;
            uint64_t waitValue = 0, signalValue = 0;
            uint64_t exchange = 0, bytes = 0;
            uint32_t textures = 0;
            bool timed = false;
            bool submitted = false;
            TrackedCopies trackedCopies;
        };
        static constexpr uint32_t SlotCount = 8;
        std::array<Slot, SlotCount> slots{};
        uint32_t slot = 0;

        bool CopyOk(VkResult result, const char* operation, uint64_t waitValue = 0, uint64_t signalValue = 0,
            const Slot* batch = nullptr)
        {
            if (result == VK_SUCCESS) return true;
            // Reconfiguring the helper does not replace DXVK's VkDevice.
            if (result == VK_ERROR_DEVICE_LOST)
            {
                if (deviceLost.exchange(true)) return false;
                Log("DXVK VK_ERROR_DEVICE_LOST during %s (wait %llu, signal %llu)", operation, waitValue, signalValue);
            }
            else if (Report(copyFailures))
                Log("DXVK %s failed: VkResult %d (wait %llu, signal %llu)", operation, int(result), waitValue, signalValue);
            else return false;
            if (batch)
                Log("DXVK transfer slot %u: %s", unsigned(batch - slots.data()), CopyNames[batch->direction]);
            return false;
        }

        struct SharedImage
        {
            VkImage image = VK_NULL_HANDLE;
            VkDeviceMemory memory = VK_NULL_HANDLE;
            VkFormat format = VK_FORMAT_UNDEFINED;
            VkExtent3D extent{};
        };
        std::array<SharedImage, TextureCount> images{};
        VkSemaphore inputSemaphore = VK_NULL_HANDLE;    // the game signals it, the helper waits
        VkSemaphore outputSemaphore = VK_NULL_HANDLE;   // the helper signals it, the game waits
        VkSemaphore presentSemaphore = VK_NULL_HANDLE;  // presentation: the helper is done with Present and HudLess

        bool CopyImageInfo(IDirect3DResource9* texture, size_t index, VkImageUsageFlagBits use, GameImage& image)
        {
            const auto& shared = images[index];
            if (shared.image && GetGameImage(texture, image) && (image.usage & use) &&
                image.samples == VK_SAMPLE_COUNT_1_BIT && image.format == shared.format &&
                image.extent.width == Width(index) && image.extent.height == Height(index) &&
                image.extent.width <= shared.extent.width && image.extent.height <= shared.extent.height)
                return true;

            static uint32_t reported = 0;
            if (Report(reported))
                Log("DXVK %s %zu: format %d %ux%u samples %u usage 0x%x layout %d, expected %d %ux%u within %ux%u",
                    use == VK_IMAGE_USAGE_TRANSFER_SRC_BIT ? "input" : "output", index, image.format,
                    image.extent.width, image.extent.height, unsigned(image.samples), image.usage, image.layout,
                    shared.format, Width(index), Height(index), shared.extent.width, shared.extent.height);
            return false;
        }

        void DestroySemaphores()
        {
            for (auto semaphore : { &inputSemaphore, &outputSemaphore, &presentSemaphore })
            {
                if (*semaphore)
                    vk.vkDestroySemaphore(device, *semaphore, nullptr);
                *semaphore = VK_NULL_HANDLE;
            }
        }

        // Vulkan formats of the shared textures and of the game textures copied from and to them
        static constexpr VkFormat Formats[] =
        {
            VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R32_SFLOAT, VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT,
            VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT,
            VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT,
            VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT, // RtGlassReflection, RtGlassSceneColor
            VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16_SFLOAT, // RtDiffuse, RtWater, RtMaterial
            VK_FORMAT_R16G16B16A16_SFLOAT // RtEnvironment, RGB and radial distance
        };
        static_assert(std::size(Formats) == TextureCount);

        // The frame generation's textures are the back buffer's A8R8G8B8 with eightBitFrames
        VkFormat Format(size_t index) const
        {
            return eightBitFrames && Protocol::IsFrameGenerationTexture(static_cast<Protocol::Texture>(index)) ? VK_FORMAT_B8G8R8A8_UNORM : Formats[index];
        }

        bool Init(IDirect3DDevice9* realDevice)
        {
            if (FAILED(realDevice->QueryInterface(__uuidof(ID3D9VkInteropDevice), reinterpret_cast<void**>(&interop))) || !interop)
                return false;

            interop->GetVulkanHandles(&instance, &physicalDevice, &device);
            uint32_t queueIndex = 0;
            interop->GetSubmissionQueue(&queue, &queueIndex, &queueFamily);
            if (!instance || !physicalDevice || !device || !queue || !vk.Load(instance, device))
                return false;

            VkPhysicalDeviceIDProperties id{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES };
            VkPhysicalDeviceProperties2 properties{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 };
            properties.pNext = &id;
            vk.vkGetPhysicalDeviceProperties2(physicalDevice, &properties);
            if (!id.deviceLUIDValid)
                return false;
            std::memcpy(&luid, id.deviceLUID, sizeof(luid));
            vendorId = properties.properties.vendorID;
            wine = IsWine();

            timestampMs = properties.properties.limits.timestampPeriod / 1000000.0;
#ifdef VK_EXT_calibrated_timestamps
            if (vk.vkGetCalibratedTimestampsEXT)
            {
                auto domains = vk.vkGetPhysicalDeviceCalibrateableTimeDomainsEXT;
                uint32_t n=0;
                bool qpc=false, gpu=false;
                if (domains && domains(physicalDevice,&n,nullptr)==VK_SUCCESS && n)
                {
                    std::vector<VkTimeDomainEXT> list(n);
                    if (domains(physicalDevice,&n,list.data())==VK_SUCCESS)
                        for (auto d:list)
                        {
                            qpc |= d==VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_EXT;
                            gpu |= d==VK_TIME_DOMAIN_DEVICE_EXT;
                        }
                }
                if (!qpc || !gpu) vk.vkGetCalibratedTimestampsEXT=nullptr;
            }
#endif
            if (vk.vkGetPhysicalDeviceQueueFamilyProperties && vk.vkCreateQueryPool && vk.vkDestroyQueryPool &&
                vk.vkCmdResetQueryPool && vk.vkCmdWriteTimestamp && vk.vkGetQueryPoolResults)
            {
                uint32_t n = 0;
                vk.vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &n, nullptr);
                std::vector<VkQueueFamilyProperties> families(n);
                if (n) vk.vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &n, families.data());
                const auto bits = queueFamily < n ? families[queueFamily].timestampValidBits : 0;
                if (bits && bits <= 64) timestampMask = UINT64_MAX >> (64 - bits);
            }

            VkCommandPoolCreateInfo poolInfo{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
            poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
            poolInfo.queueFamilyIndex = queueFamily;
            if (!CopyOk(vk.vkCreateCommandPool(device, &poolInfo, nullptr, &pool), "vkCreateCommandPool"))
                return false;

            VkCommandBuffer buffers[SlotCount]{};
            VkCommandBufferAllocateInfo allocate{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
            allocate.commandPool = pool;
            allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            allocate.commandBufferCount = SlotCount;
            if (!CopyOk(vk.vkAllocateCommandBuffers(device, &allocate, buffers), "vkAllocateCommandBuffers"))
                return false;

            for (uint32_t i = 0; i < SlotCount; ++i)
            {
                auto& s = slots[i];
                s.command = buffers[i];
                s.query = i * 2;
                VkFenceCreateInfo fenceInfo{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
                if (!CopyOk(vk.vkCreateFence(device, &fenceInfo, nullptr, &s.fence), "vkCreateFence"))
                    return false;
            }
            return true;
        }

        bool CopiesComplete(IDirect3DResource9* targetTexture) override
        {
            if (deviceLost) return false;
            for (auto& s : slots)
            {
                if (!s.submitted || (targetTexture && !s.trackedCopies.Uses(targetTexture))) continue;
                if (!Acquire(s, false)) return false;
            }
            return true;
        }

        bool ReleaseImports() override
        {
            // Retire each completed slot once. A pending slot keeps the
            // entire import set alive until the next render-thread poll.
            if (!CopiesComplete(nullptr)) return false;
            for (auto& image : images)
            {
                if (image.image)
                    vk.vkDestroyImage(device, image.image, nullptr);
                if (image.memory)
                    vk.vkFreeMemory(device, image.memory, nullptr);
                image = {};
            }
            if (copyQueries) vk.vkDestroyQueryPool(device, copyQueries, nullptr);
            copyQueries = VK_NULL_HANDLE;
            DestroySemaphores();
            width = height = outputWidth = outputHeight = 0;
            frameGeneration = false;
            eightBitFrames = false;
            return true;
        }

        // Windows: a D3D12 resource handle. Wine: the same as an opaque handle, which is what vkd3d-proton exports
        // and every winevulkan imports; the image then has the usage vkd3d-proton gives a texture without flags.
        bool ImportImage(SharedImage& target, HANDLE handle, VkFormat format, uint32_t w, uint32_t h)
        {
            auto handleType = wine ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT : VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
            VkExternalMemoryImageCreateInfo external{ VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO };
            external.handleTypes = handleType;

            VkImageCreateInfo info{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
            info.pNext = &external;
            info.imageType = VK_IMAGE_TYPE_2D;
            info.format = format;
            info.extent = { w, h, 1 };
            info.mipLevels = 1;
            info.arrayLayers = 1;
            info.samples = VK_SAMPLE_COUNT_1_BIT;
            info.tiling = VK_IMAGE_TILING_OPTIMAL;
            info.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | (wine ? VK_IMAGE_USAGE_SAMPLED_BIT : 0);
            info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            if (auto vr = vk.vkCreateImage(device, &info, nullptr, &target.image); vr != VK_SUCCESS)
            {
                target.image = VK_NULL_HANDLE;
                return CopyOk(vr, "vkCreateImage");
            }
            target.format = format;
            target.extent = info.extent;

            VkMemoryRequirements requirements{};
            vk.vkGetImageMemoryRequirements(device, target.image, &requirements);

            // Opaque handles have no handle properties: the exporter's memory is plain device local memory
            auto types = requirements.memoryTypeBits;
            if (!wine)
            {
                VkMemoryWin32HandlePropertiesKHR handleProperties{ VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR };
                if (!CopyOk(vk.vkGetMemoryWin32HandlePropertiesKHR(device, handleType, handle, &handleProperties),
                        "vkGetMemoryWin32HandlePropertiesKHR"))
                    return false;
                types &= handleProperties.memoryTypeBits;
            }

            VkPhysicalDeviceMemoryProperties memoryProperties{};
            vk.vkGetPhysicalDeviceMemoryProperties(physicalDevice, &memoryProperties);
            uint32_t typeIndex = UINT32_MAX;
            for (uint32_t i = 0; i < memoryProperties.memoryTypeCount; ++i)
            {
                auto flags = memoryProperties.memoryTypes[i].propertyFlags;
                if (!(types & (1u << i)) || !(flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
                    continue;
                if (typeIndex == UINT32_MAX || flags == VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)
                    typeIndex = i;
                if (flags == VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)
                    break;
            }
            if (typeIndex == UINT32_MAX)
            {
                Log("import: no device local memory type in %08x", requirements.memoryTypeBits);
                return false;
            }

            VkMemoryDedicatedAllocateInfo dedicated{ VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO };
            dedicated.image = target.image;

            VkImportMemoryWin32HandleInfoKHR import{ VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR };
            import.pNext = &dedicated;
            import.handleType = handleType;
            import.handle = handle;

            VkMemoryAllocateInfo allocate{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
            allocate.pNext = &import;
            allocate.allocationSize = requirements.size;
            allocate.memoryTypeIndex = typeIndex;
            if (auto vr = vk.vkAllocateMemory(device, &allocate, nullptr, &target.memory); vr != VK_SUCCESS)
            {
                target.memory = VK_NULL_HANDLE;
                Log("import: vkAllocateMemory %d (size %llu, type %u)", vr, static_cast<unsigned long long>(allocate.allocationSize), allocate.memoryTypeIndex);
                return CopyOk(vr, "vkAllocateMemory");
            }

            return CopyOk(vk.vkBindImageMemory(device, target.image, target.memory, 0), "vkBindImageMemory");
        }

        bool CreateTimelineSemaphore(VkSemaphore& semaphore, const VkExportSemaphoreCreateInfo* exportInfo = nullptr)
        {
            VkSemaphoreTypeCreateInfo type{ VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO };
            type.pNext = exportInfo;
            type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
            VkSemaphoreCreateInfo info{ VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
            info.pNext = &type;
            if (CopyOk(vk.vkCreateSemaphore(device, &info, nullptr, &semaphore), "vkCreateSemaphore")) return true;
            semaphore = VK_NULL_HANDLE;
            return false;
        }

        // A timeline semaphore of the game, its handle duplicated into the helper
        bool ExportSemaphore(VkSemaphore& semaphore, HANDLE helperProcess, uint64_t& target)
        {
            VkExportSemaphoreCreateInfo exportInfo{ VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO };
            exportInfo.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
            if (!CreateTimelineSemaphore(semaphore, &exportInfo)) return false;

            HANDLE handle = nullptr;
            VkSemaphoreGetWin32HandleInfoKHR get{ VK_STRUCTURE_TYPE_SEMAPHORE_GET_WIN32_HANDLE_INFO_KHR };
            get.semaphore = semaphore;
            get.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
            HANDLE duplicate = nullptr;
            if (!CopyOk(vk.vkGetSemaphoreWin32HandleKHR(device, &get, &handle), "vkGetSemaphoreWin32HandleKHR"))
                return false;
            if (!handle ||
                !DuplicateHandle(GetCurrentProcess(), handle, helperProcess, &duplicate, 0, FALSE, DUPLICATE_SAME_ACCESS | DUPLICATE_CLOSE_SOURCE))
            {
                Log("game fence: the semaphore could not be shared (handle %p)", handle);
                return false;
            }
            target = reinterpret_cast<uint64_t>(duplicate);
            return true;
        }

        bool PrepareGameFence(Protocol::Shared& shared, HANDLE helperProcess) override
        {
            if (!wine || !vk.vkGetSemaphoreWin32HandleKHR || !helperProcess)
                return false;
            if (ExportSemaphore(inputSemaphore, helperProcess, shared.InputFenceHandle) &&
                ExportSemaphore(outputSemaphore, helperProcess, shared.OutputFenceHandle))
                return true;
            // A handle already duplicated into the helper stays in shared: the helper closes it, without GameFence
            DestroySemaphores();
            return false;
        }

        // A D3D12 fence of the helper as a timeline semaphore
        bool ImportFence(VkSemaphore& semaphore, HANDLE handle)
        {
            if (!handle || !CreateTimelineSemaphore(semaphore)) return false;
            VkImportSemaphoreWin32HandleInfoKHR import{ VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR };
            import.semaphore = semaphore;
            import.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
            import.handle = handle;
            return CopyOk(vk.vkImportSemaphoreWin32HandleKHR(device, &import), "vkImportSemaphoreWin32HandleKHR");
        }

        // Evaluate released the previous imports before the helper's Configure
        bool Import(Protocol::Shared& shared, uint32_t w, uint32_t h, uint32_t ow, uint32_t oh) override
        {
            bool ok = true;
            eightBitFrames = (shared.Flags & Protocol::ConfigureFlags::EightBitFrames) != 0;
            for (size_t i = 0; i < images.size(); ++i)
            {
                auto handle = reinterpret_cast<HANDLE>(shared.TextureHandles[i]);
                const auto tex = static_cast<Protocol::Texture>(i);
                if (!handle && Protocol::IsOptionalTexture(tex, shared.ConfigureBackend, shared.Flags))
                    continue;
                const auto iw = Protocol::TextureDimension(tex,w,ow);
                const auto ih = Protocol::TextureDimension(tex,h,oh);
                ok = handle && ImportImage(images[i], handle, Format(i), iw, ih);
                if (!ok)
                {
                    Log("import: shared texture %zu (%ux%u) failed, handle %p", i, iw, ih, handle);
                    break;
                }
            }

            if (ok && wine)
            {
                // The game's own semaphores, or without them the CPU waits
                if (!gameFence)
                    DestroySemaphores();
            }
            else if (ok)
            {
                ok = ImportFence(inputSemaphore, reinterpret_cast<HANDLE>(shared.InputFenceHandle)) &&
                    ImportFence(outputSemaphore, reinterpret_cast<HANDLE>(shared.OutputFenceHandle)) &&
                    (!shared.PresentFenceHandle || ImportFence(presentSemaphore, reinterpret_cast<HANDLE>(shared.PresentFenceHandle)));
                if (!ok)
                    Log("import: the helper's fences could not be imported");
            }
            CloseSharedHandles(shared);

            if (!ok)
            {
                ReleaseImports();
                return false;
            }

            width = w;
            height = h;
            outputWidth = ow;
            outputHeight = oh;
            directPresent = presentSemaphore != VK_NULL_HANDLE;
            frameGeneration = images[static_cast<size_t>(Protocol::Texture::Present)].image && images[static_cast<size_t>(Protocol::Texture::Generated)].image;
            return true;
        }

        // Timing is optional. Only a lost device must abort the transfer.
        bool BeginCopyTiming(Slot& s)
        {
            s.timed = false;
            if (!Timing::enabled || !timestampMask || timestampMs <= 0) return true;
            if (!copyQueries)
            {
                VkQueryPoolCreateInfo info{ VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
                info.queryType = VK_QUERY_TYPE_TIMESTAMP;
                info.queryCount = static_cast<uint32_t>(2 * slots.size());
                const auto result = vk.vkCreateQueryPool(device, &info, nullptr, &copyQueries);
                if (result != VK_SUCCESS)
                {
                    copyQueries = VK_NULL_HANDLE;
                    timestampMask = 0;
                    return result != VK_ERROR_DEVICE_LOST || CopyOk(result, "vkCreateQueryPool");
                }
            }
            s.timed = true;
            s.exchange = s.direction == SceneInputs || s.direction == SceneOutputs ? Timing::exchange : 0;
            s.bytes=0;
            s.textures=0;
            vk.vkCmdResetQueryPool(s.command, copyQueries, s.query, 2);
            vk.vkCmdWriteTimestamp(s.command, VK_PIPELINE_STAGE_TRANSFER_BIT, copyQueries, s.query);
            return true;
        }

        void CountCopy(Slot& s,size_t i)
        {
            if (!s.timed || !s.exchange) return;
            const auto format=Format(i);
            const unsigned bpp=format==VK_FORMAT_R16G16B16A16_SFLOAT ? 8u : format==VK_FORMAT_R16_SFLOAT ? 2u : 4u;
            s.bytes+=uint64_t(Width(i))*Height(i)*bpp;
            s.textures|=1u<<i;
        }

        bool ReadCopyTiming(Slot& s)
        {
            if (!s.timed) return true;
            s.timed = false;
            uint64_t ticks[2]{};
            const auto result = vk.vkGetQueryPoolResults(device, copyQueries, s.query, 2, sizeof(ticks), ticks,
                sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);
            if (result != VK_SUCCESS)
                return result != VK_ERROR_DEVICE_LOST || CopyOk(result, "vkGetQueryPoolResults", s.waitValue, s.signalValue, &s);
            const uint32_t i = s.direction;
            const double duration = double((ticks[1] - ticks[0]) & timestampMask) * timestampMs;
            copyMs[i] += duration;
            if (s.exchange)
            {
                uint64_t clock[2]{}, deviation=0;
#ifdef VK_EXT_calibrated_timestamps
                if (vk.vkGetCalibratedTimestampsEXT)
                {
                    const VkCalibratedTimestampInfoEXT domains[]={
                        {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT,nullptr,VK_TIME_DOMAIN_DEVICE_EXT},
                        {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT,nullptr,VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_EXT}};
                    const auto calibration = vk.vkGetCalibratedTimestampsEXT(device, 2, domains, clock, &deviation);
                    if (calibration == VK_ERROR_DEVICE_LOST)
                        return CopyOk(calibration, "vkGetCalibratedTimestampsEXT", s.waitValue, s.signalValue, &s);
                    if (calibration != VK_SUCCESS)
                        clock[0] = clock[1] = deviation = 0;
                }
#endif
                Log("DXVK copy_id=%llu direction=%u copy_ms=%.6f start_tick=%llu end_tick=%llu tick_ns=%.9f mask=%llu gpu_ref=%llu qpc_ref=%llu deviation_ns=%llu bytes=%llu textures=%u",
                    s.exchange,i,duration,ticks[0],ticks[1],timestampMs*1e6,timestampMask,clock[0],clock[1],deviation,s.bytes,s.textures);
            }
            if (++copyCount[i] == 300)
            {
                Log("DXVK GPU copies: %s %.3f ms per batch over %u submissions", CopyNames[i], copyMs[i] / copyCount[i], copyCount[i]);
                copyCount[i] = 0;
                copyMs[i] = 0;
            }
            return true;
        }

        bool Acquire(Slot& s, bool wait = true)
        {
            if (deviceLost) return false;
            if (!s.submitted) return true;
            {
                Timing::Scope timed(Upscaler::TimingPart::FenceWait);
                const auto result = vk.vkWaitForFences(device, 1, &s.fence, VK_TRUE, wait ? 2000000000ull : 0ull);
                if (!wait && result == VK_TIMEOUT) return false;
                if (!CopyOk(result, "vkWaitForFences", s.waitValue, s.signalValue, &s)) return false;
            }
            if (!CopyOk(vk.vkResetFences(device, 1, &s.fence), "vkResetFences", s.waitValue, s.signalValue, &s))
                return false;
            s.submitted = false;
            return ReadCopyTiming(s);
        }

        VkCommandBuffer BeginCopy(CopyKind direction)
        {
            slot = (slot + 1) % SlotCount;
            auto& s = slots[slot];
            if (!Acquire(s)) return VK_NULL_HANDLE;
            VkCommandBufferBeginInfo begin{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
            begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            if (!CopyOk(vk.vkResetCommandBuffer(s.command, 0), "vkResetCommandBuffer") ||
                !CopyOk(vk.vkBeginCommandBuffer(s.command, &begin), "vkBeginCommandBuffer"))
                return VK_NULL_HANDLE;
            s.direction = direction;
            return BeginCopyTiming(s) ? s.command : VK_NULL_HANDLE;
        }

        bool SubmitCopy(Slot& s, const TrackedCopies& targets, VkSemaphore waitSemaphore, uint64_t waitValue, uint64_t signalValue)
        {
            if (s.timed) vk.vkCmdWriteTimestamp(s.command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, copyQueries, s.query + 1);
            if (!CopyOk(vk.vkEndCommandBuffer(s.command), "vkEndCommandBuffer")) return false;

            // With CPU synchronization there are no shared timeline operations.
            if (WaitOnCpu()) waitValue = signalValue = 0;
            VkTimelineSemaphoreSubmitInfo timeline{ VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO };
            VkSubmitInfo submit{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
            submit.pNext = &timeline;
            submit.commandBufferCount = 1;
            submit.pCommandBuffers = &s.command;

            VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
            if (waitValue)
            {
                submit.waitSemaphoreCount = 1;
                submit.pWaitSemaphores = &waitSemaphore;
                submit.pWaitDstStageMask = &waitStage;
                timeline.waitSemaphoreValueCount = 1;
                timeline.pWaitSemaphoreValues = &waitValue;
            }
            if (signalValue)
            {
                submit.signalSemaphoreCount = 1;
                submit.pSignalSemaphores = &inputSemaphore;
                timeline.signalSemaphoreValueCount = 1;
                timeline.pSignalSemaphoreValues = &signalValue;
            }

            Timing::Scope timed(Upscaler::TimingPart::Submit);
            interop->LockSubmissionQueue();
            const auto result = vk.vkQueueSubmit(queue, 1, &submit, s.fence);
            interop->ReleaseSubmissionQueue();
            if (!CopyOk(result, "vkQueueSubmit", waitValue, signalValue, &s)) return false;
            s.waitValue = waitValue;
            s.signalValue = signalValue;
            s.trackedCopies = targets;
            s.submitted = true;
            return true;
        }

        bool SubmitInputs(const Inputs& inputs, uint64_t signalValue, uint64_t waitValue, uint32_t activeW, uint32_t activeH) override
        {
            if (deviceLost) return false;
            // This frame's render size: the inputs are copied into the top-left of the shared textures, which dynamic
            // resolution makes larger. The size of the copies and the check of the game's textures below.
            if (activeW && activeH)
            {
                width = activeW;
                height = activeH;
            }
            // Everything the game rendered so far must reach the queue first. Before the images are asked for, too: DXVK
            // can give a texture new storage (relocation), which only its command thread knows about.
            {
                Timing::Scope timed(Upscaler::TimingPart::Flush);
                if (Timing::exchange && activeW) Timing::flushBegin=Timing::Now();
                interop->FlushRenderingCommands();
                if (Timing::exchange && activeW) Timing::flushEnd=Timing::Now();
            }

            auto imagesStart = Timing::Start();
            GameImage sources[TextureCount];
            for (size_t i = 0; i < TextureCount; ++i)
            {
                if (!inputs[i])
                    continue;
                if (!CopyImageInfo(inputs[i], i, VK_IMAGE_USAGE_TRANSFER_SRC_BIT, sources[i]))
                {
                    // This is the only point that requests staging. No slot
                    // has been acquired and no GPU wait has been submitted.
                    if (i == size_t(Protocol::Texture::Present) && inputs[i]->GetType() == D3DRTYPE_SURFACE)
                        directPresent = false;
                    Timing::Add(Upscaler::TimingPart::Images, imagesStart);
                    return false;
                }
            }
            Timing::Add(Upscaler::TimingPart::Images, imagesStart);

            const auto cmd = BeginCopy(activeW ? SceneInputs : PresentInputs);
            if (!cmd) return false;
            auto& s = slots[slot];
            VkImageMemoryBarrier before[TextureCount * 2];
            VkImageMemoryBarrier after[TextureCount * 2];
            uint32_t barriers = 0;
            for (size_t i = 0; i < TextureCount; ++i)
            {
                if (!inputs[i])
                    continue;
                auto shared = images[i].image;
                // A texture given twice (the frame before the HUD missing) is transitioned once
                bool repeated = false;
                for (size_t j = 0; j < i; ++j)
                    repeated = repeated || (inputs[j] && sources[j].image == sources[i].image);
                if (!repeated)
                {
                    before[barriers] = ImageBarrier(sources[i].image, sources[i].layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
                    after[barriers++] = ImageBarrier(sources[i].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sources[i].layout, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
                }
                before[barriers] = ImageBarrier(shared, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
                // Handed over to D3D12, where it is in the common state
                after[barriers++] = ImageBarrier(shared, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_WRITE_BIT, 0, queueFamily, VK_QUEUE_FAMILY_EXTERNAL);
            }

            vk.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, barriers, before);
            for (size_t i = 0; i < TextureCount; ++i)
            {
                if (!inputs[i])
                    continue;
                CountCopy(s,i);
                auto copy = FullCopy(Width(i), Height(i));
                vk.vkCmdCopyImage(cmd, sources[i].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, images[i].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
            }
            vk.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, barriers, after);
            if (!SubmitCopy(s, TrackedCopies::From(inputs), presentSemaphore, waitValue, signalValue)) return false;
            // Under Wine without game semaphores the helper reads only after the copy completes.
            return !WaitOnCpu() || Acquire(s);
        }

        bool SubmitOutputs(Textures& outputs, uint64_t waitValue, bool afterInputs) override
        {
            if (deviceLost) return false;
            const size_t required = RequiredOutput(outputs);
            // The target's current storage, as for the inputs. Right after them DXVK's command thread is idle and nothing
            // new was recorded: a second wait for it would only cost the render thread.
            if (!afterInputs)
            {
                Timing::Scope timed(Upscaler::TimingPart::Flush);
                interop->FlushRenderingCommands();
            }

            GameImage targets[TextureCount]{};
            {
                Timing::Scope timed(Upscaler::TimingPart::Images);
                for (size_t i = 0; i < TextureCount; ++i)
                {
                    if (!outputs[i]) continue;
                    if (!CopyImageInfo(outputs[i], i, VK_IMAGE_USAGE_TRANSFER_DST_BIT, targets[i]))
                        outputs[i] = nullptr;
                }
            }
            if (!outputs[required])
            {
                if (Report(copyFailures)) Log("DXVK required output texture %zu unavailable or incompatible", required);
                return false;
            }
            const auto cmd = BeginCopy(required == size_t(Protocol::Texture::Generated) ? GeneratedOutput : SceneOutputs);
            if (!cmd) return false;
            auto& s = slots[slot];
            VkImageMemoryBarrier before[TextureCount * 2], after[TextureCount * 2];
            uint32_t count = 0;
            for (size_t i = 0; i < TextureCount; ++i)
            {
                if (!outputs[i]) continue;
                auto src = images[i].image;
                auto& dst = targets[i];
                before[count] = ImageBarrier(src, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    0, VK_ACCESS_TRANSFER_READ_BIT, VK_QUEUE_FAMILY_EXTERNAL, queueFamily);
                after[count++] = ImageBarrier(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                    VK_ACCESS_TRANSFER_READ_BIT, 0, queueFamily, VK_QUEUE_FAMILY_EXTERNAL);
                before[count] = ImageBarrier(dst.image, dst.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
                after[count++] = ImageBarrier(dst.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, dst.layout,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
            }
            vk.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, count, before);
            for (size_t i = 0; i < TextureCount; ++i)
            {
                if (!outputs[i]) continue;
                CountCopy(s,i);
                auto copy = FullCopy(Width(i), Height(i));
                vk.vkCmdCopyImage(cmd, images[i].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    targets[i].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
            }
            vk.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, count, after);
            return SubmitCopy(s, TrackedCopies::From(outputs), outputSemaphore, waitValue, 0);
        }

        void SignalFromCpu(uint64_t value) override
        {
            if (!vk.vkSignalSemaphore || !vk.vkGetSemaphoreCounterValue)
                return;
            for (auto semaphore : { outputSemaphore, presentSemaphore })
            {
                if (deviceLost) return;
                uint64_t current = 0;
                if (!semaphore || !CopyOk(vk.vkGetSemaphoreCounterValue(device, semaphore, &current), "vkGetSemaphoreCounterValue") || current >= value)
                    continue;
                VkSemaphoreSignalInfo signal{ VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO };
                signal.semaphore = semaphore;
                signal.value = value;
                CopyOk(vk.vkSignalSemaphore(device, &signal), "vkSignalSemaphore", 0, value);
            }
        }
    };

    // ---------------------------------------------------------------------------------------------
    // D3D9on12

    DXGI_FORMAT TypelessFormat(DXGI_FORMAT format)
    {
        switch (format)
        {
        case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM: case DXGI_FORMAT_R16G16B16A16_UINT:
        case DXGI_FORMAT_R16G16B16A16_SNORM: case DXGI_FORMAT_R16G16B16A16_SINT:
            return DXGI_FORMAT_R16G16B16A16_TYPELESS;
        case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R32_UINT: case DXGI_FORMAT_R32_SINT:
            return DXGI_FORMAT_R32_TYPELESS;
        case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R16G16_UINT:
        case DXGI_FORMAT_R16G16_SNORM: case DXGI_FORMAT_R16G16_SINT:
            return DXGI_FORMAT_R16G16_TYPELESS;
        case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_R16_UINT:
        case DXGI_FORMAT_R16_SNORM: case DXGI_FORMAT_R16_SINT:
            return DXGI_FORMAT_R16_TYPELESS;
        case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            return DXGI_FORMAT_B8G8R8A8_TYPELESS;
        default:
            return format;
        }
    }

    D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
    {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = resource;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = before;
        barrier.Transition.StateAfter = after;
        return barrier;
    }

    class D3D12Bridge : public Bridge
    {
    public:
        IDirect3DDevice9* device9 = nullptr;
        IDirect3DDevice9On12* on12 = nullptr;
        ID3D12Device* device = nullptr;
        ID3D12CommandQueue* queue = nullptr;
        ID3D12Fence* fence = nullptr;          // completion of the copies, for D3D9on12 and the command allocators
        uint64_t fenceValue = 0;
        HANDLE event = nullptr;

        struct Slot
        {
            ID3D12CommandAllocator* allocator = nullptr;
            ID3D12GraphicsCommandList* list = nullptr;
            IDirect3DQuery9* flush = nullptr;
            uint64_t value = 0;               // fence value the GPU is done with the slot at
            TrackedCopies trackedCopies;
        };
        std::array<Slot, 8> slots{};
        uint32_t slot = 0;

        std::array<ID3D12Resource*, TextureCount> images{};
        std::array<D3D12_RESOURCE_DESC, TextureCount> descriptions{};
        ID3D12Fence* inputFence = nullptr;      // signalled here, waited for by the helper
        ID3D12Fence* outputFence = nullptr;     // signalled by the helper, waited for here
        ID3D12Fence* presentFence = nullptr;    // presentation: the helper is done with Present and HudLess

        bool Init(IDirect3DDevice9* realDevice)
        {
            if (FAILED(realDevice->QueryInterface(__uuidof(IDirect3DDevice9On12), reinterpret_cast<void**>(&on12))) || !on12)
                return false;
            if (FAILED(on12->GetD3D12Device(IID_PPV_ARGS(&device))) || !device)
                return false;

            device9 = realDevice;
            luid = device->GetAdapterLuid();
            vendorId = AdapterVendor(realDevice);

            D3D12_COMMAND_QUEUE_DESC queueDesc{};
            queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            if (FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue))))
                return false;
            if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
                return false;

            for (auto& s : slots)
            {
                if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.allocator))))
                    return false;
                if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s.allocator, nullptr, IID_PPV_ARGS(&s.list))))
                    return false;
                s.list->Close();
            }

            event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            return event != nullptr;
        }

        bool WaitFor(uint64_t value)
        {
            Timing::Scope timed(Upscaler::TimingPart::FenceWait);
            return D3D12Sync::WaitForFence(fence, value, event, 2000);
        }

        bool Acquire(Slot& s)
        {
            return WaitFor(s.value) && SUCCEEDED(s.allocator->Reset()) && SUCCEEDED(s.list->Reset(s.allocator, nullptr));
        }

        // Advances the fence after the work submitted so far: D3D9on12 waits for it before it uses a returned
        // resource again
        uint64_t SignalCopies()
        {
            if (fenceValue == UINT64_MAX || FAILED(queue->Signal(fence, ++fenceValue)))
                fenceValue = UINT64_MAX;
            return fenceValue;
        }

        bool Return(IDirect3DResource9* texture, ID3D12Resource*& resource, size_t index)
        {
            ID3D12Fence* fences[] = { fence };
            UINT64 values[] = { fenceValue };
            const HRESULT result = on12->ReturnUnderlyingResource(texture, fenceValue == UINT64_MAX ? 0u : 1u, values, fences);
            resource->Release();
            resource = nullptr;
            if (SUCCEEDED(result)) return true;
            static uint32_t reported = 0;
            if (Report(reported))
                Log("D3D9on12 ReturnUnderlyingResource failed for texture %zu: 0x%08x (fence %llu)", index, unsigned(result), fenceValue);
            return false;
        }

        // Shared descriptions are immutable for this import. Only the game
        // resource can change between frames, including a render scale change.
        bool MatchesSize(ID3D12Resource* resource, size_t index) const
        {
            const auto d = resource->GetDesc();
            const auto& shared = descriptions[index];
            if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.SampleDesc.Count == 1 &&
                d.Width == Width(index) && d.Height == Height(index) &&
                d.Width <= shared.Width && d.Height <= shared.Height &&
                TypelessFormat(d.Format) == TypelessFormat(shared.Format))
                return true;
            static uint32_t reported = 0;
            if (Report(reported))
                Log("D3D9on12 texture %zu: format %d %llux%u samples %u, expected %d %ux%u within %llux%u",
                    index, d.Format, d.Width, d.Height, d.SampleDesc.Count, shared.Format, Width(index), Height(index),
                    shared.Width, shared.Height);
            return false;
        }

        void SignalFromCpu(uint64_t value) override
        {
            for (auto shared : { outputFence, presentFence })
                if (shared && shared->GetCompletedValue() < value)
                    shared->Signal(value);
        }

        bool CopiesComplete(IDirect3DResource9* targetTexture) override
        {
            const auto done = fence->GetCompletedValue();
            if (done == UINT64_MAX) return false;
            if (!targetTexture) return done >= fenceValue;
            for (const auto& s : slots)
                if (done < s.value && s.trackedCopies.Uses(targetTexture)) return false;
            return true;
        }

        bool ReleaseImports() override
        {
            if (!CopiesComplete(nullptr)) return false;
            for (auto& s : slots)
                if (s.flush) { s.flush->Release(); s.flush = nullptr; }
            for (auto& image : images)
            {
                if (image)
                    image->Release();
                image = nullptr;
            }
            for (auto shared : { &inputFence, &outputFence, &presentFence })
            {
                if (*shared)
                    (*shared)->Release();
                *shared = nullptr;
            }
            width = height = outputWidth = outputHeight = 0;
            frameGeneration = false;
            eightBitFrames = false;
            return true;
        }

        bool Import(Protocol::Shared& shared, uint32_t w, uint32_t h, uint32_t ow, uint32_t oh) override
        {
            bool ok = true;
            for (size_t i = 0; i < images.size(); ++i)
            {
                auto handle = reinterpret_cast<HANDLE>(shared.TextureHandles[i]);
                const auto tex = static_cast<Protocol::Texture>(i);
                if (!handle && Protocol::IsOptionalTexture(tex, shared.ConfigureBackend, shared.Flags))
                    continue;
                ok = ok && handle && SUCCEEDED(device->OpenSharedHandle(handle, IID_PPV_ARGS(&images[i]))) && images[i];
                if (!ok) break;
                descriptions[i] = images[i]->GetDesc();
                const auto& d = descriptions[i];
                ok = d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.SampleDesc.Count == 1 &&
                    d.Width == Protocol::TextureDimension(tex,w,ow) && d.Height == Protocol::TextureDimension(tex,h,oh);
                if (!ok) break;
            }
            auto inputHandle = reinterpret_cast<HANDLE>(shared.InputFenceHandle);
            auto outputHandle = reinterpret_cast<HANDLE>(shared.OutputFenceHandle);
            ok = ok && inputHandle && SUCCEEDED(device->OpenSharedHandle(inputHandle, IID_PPV_ARGS(&inputFence)));
            ok = ok && outputHandle && SUCCEEDED(device->OpenSharedHandle(outputHandle, IID_PPV_ARGS(&outputFence)));
            if (auto presentHandle = reinterpret_cast<HANDLE>(shared.PresentFenceHandle))
                ok = ok && SUCCEEDED(device->OpenSharedHandle(presentHandle, IID_PPV_ARGS(&presentFence)));
            CloseSharedHandles(shared);

            if (!ok)
            {
                ReleaseImports();
                return false;
            }

            width = w;
            height = h;
            outputWidth = ow;
            outputHeight = oh;
            frameGeneration = images[static_cast<size_t>(Protocol::Texture::Present)] && images[static_cast<size_t>(Protocol::Texture::Generated)];
            eightBitFrames = (shared.Flags & Protocol::ConfigureFlags::EightBitFrames) != 0;
            return true;
        }

        bool SubmitInputs(const Inputs& inputs, uint64_t signalValue, uint64_t waitValue, uint32_t activeW, uint32_t activeH) override
        {
            // This frame's render size, copied into the top-left of the (possibly larger) shared textures
            if (activeW && activeH)
            {
                width = activeW;
                height = activeH;
            }
            slot = (slot + 1) % slots.size();
            auto& s = slots[slot];
            if (!Acquire(s)) return false;
            // D3D9on12 records into command lists of its own, which have to reach the GPU before this queue can
            // wait for them. An event query is the D3D9 way to submit them.
            {
                Timing::Scope timed(Upscaler::TimingPart::Flush);
                if ((!s.flush && FAILED(device9->CreateQuery(D3DQUERYTYPE_EVENT, &s.flush))) || !s.flush ||
                    FAILED(s.flush->Issue(D3DISSUE_END)) || FAILED(s.flush->GetData(nullptr, 0, D3DGETDATA_FLUSH)))
                {
                    s.list->Close();
                    return false;
                }
            }

            // Unwrapping makes the queue wait for the D3D9 work on the resource, and leaves it in the common state
            ID3D12Resource* sources[TextureCount]{};
            bool unwrapped[TextureCount]{};     // a texture given twice is unwrapped, transitioned and returned once
            bool ok = true;
            auto imagesStart = Timing::Start();
            for (size_t i = 0; i < TextureCount && ok; ++i)
            {
                if (!inputs[i])
                    continue;
                for (size_t j = 0; j < i && !sources[i]; ++j)
                    if (inputs[j] == inputs[i])
                        sources[i] = sources[j];
                if (!sources[i])
                {
                    ok = SUCCEEDED(on12->UnwrapUnderlyingResource(inputs[i], queue, IID_PPV_ARGS(&sources[i]))) && sources[i];
                    unwrapped[i] = ok;
                }
                ok = ok && images[i] && MatchesSize(sources[i],i);
            }
            Timing::Add(Upscaler::TimingPart::Images, imagesStart);

            if (ok)
            {
                D3D12_RESOURCE_BARRIER before[TextureCount * 2];
                D3D12_RESOURCE_BARRIER after[TextureCount * 2];
                UINT barriers = 0;
                for (size_t i = 0; i < TextureCount; ++i)
                {
                    if (!sources[i])
                        continue;
                    if (unwrapped[i])
                    {
                        before[barriers] = Transition(sources[i], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
                        after[barriers++] = Transition(sources[i], D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
                    }
                    before[barriers] = Transition(images[i], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
                    after[barriers++] = Transition(images[i], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
                }
                s.list->ResourceBarrier(barriers, before);
                for (size_t i = 0; i < TextureCount; ++i)
                    if (sources[i])
                        Protocol::CopyActiveRegion(s.list,images[i],sources[i],Width(i),Height(i));
                s.list->ResourceBarrier(barriers, after);
                ok = SUCCEEDED(s.list->Close());

                if (ok)
                {
                    if (waitValue && (!presentFence || FAILED(queue->Wait(presentFence, waitValue)))) ok = false;
                }
                if (ok)
                {
                    ID3D12CommandList* lists[] = { s.list };
                    queue->ExecuteCommandLists(1, lists);
                    ok = SUCCEEDED(queue->Signal(inputFence, signalValue));
                }
                s.value = SignalCopies();
            }
            else
            {
                s.list->Close();
                s.value = SignalCopies();
            }

            s.trackedCopies = TrackedCopies::From(inputs);
            // Return every successful unwrap even if submission or another return failed.
            for (size_t i = 0; i < TextureCount; ++i)
                if (unwrapped[i] && !Return(inputs[i], sources[i], i)) ok = false;
            return ok && s.value != UINT64_MAX;
        }

        bool SubmitOutputs(Textures& outputs, uint64_t waitValue, bool afterInputs) override
        {
            const size_t required = RequiredOutput(outputs);
            slot = (slot + 1) % slots.size();
            auto& s = slots[slot];
            if (!Acquire(s)) return false;
            ID3D12Resource* destinations[TextureCount]{};
            bool compatible[TextureCount]{};
            D3D12_RESOURCE_BARRIER before[TextureCount * 2], after[TextureCount * 2];
            UINT count = 0;
            for (size_t i = 0; i < TextureCount; ++i)
            {
                if (!outputs[i]) continue;
                auto src = images[i];
                auto& dst = destinations[i];
                if (!src || FAILED(on12->UnwrapUnderlyingResource(outputs[i], queue, IID_PPV_ARGS(&dst))) || !dst)
                {
                    outputs[i] = nullptr;
                    continue;
                }
                if (!MatchesSize(dst,i)) continue;
                compatible[i] = true;
                before[count] = Transition(src, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
                after[count++] = Transition(src, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
                before[count] = Transition(dst, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
                after[count++] = Transition(dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
            }
            if (count) s.list->ResourceBarrier(count, before);
            for (size_t i = 0; i < TextureCount; ++i)
                if (compatible[i])
                    Protocol::CopyActiveRegion(s.list,destinations[i],images[i],Width(i),Height(i));
            if (count) s.list->ResourceBarrier(count, after);
            if (!compatible[required])
            {
                static uint32_t reported = 0;
                if (Report(reported)) Log("D3D9on12 required output texture %zu unavailable or incompatible", required);
            }
            bool ok = SUCCEEDED(s.list->Close()) && compatible[required] && SUCCEEDED(queue->Wait(outputFence, waitValue));
            if (ok)
            {
                ID3D12CommandList* lists[] = { s.list };
                queue->ExecuteCommandLists(1, lists);
            }
            s.value = SignalCopies();
            s.trackedCopies = TrackedCopies::From(outputs);
            for (size_t i = 0; i < TextureCount; ++i)
            {
                if (destinations[i] && !Return(outputs[i], destinations[i], i)) ok = false;
                if (!compatible[i]) outputs[i] = nullptr;
            }
            return ok && s.value != UINT64_MAX;
        }
    };

    // ---------------------------------------------------------------------------------------------
    // Helper process

    class HelperProcess
    {
    public:
        HANDLE process = nullptr;
        HANDLE job = nullptr;
        HANDLE mapping = nullptr;
        HANDLE request = nullptr;
        HANDLE response = nullptr;
        Protocol::Shared* shared = nullptr;
        uint32_t serial = 0;

        bool Start(const std::filesystem::path& exe, const LUID& luid, bool compact = false)
        {
            auto name = std::wstring(L"Local\\GTAIV.EFLC.FusionFix.Upscaler.") + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetTickCount64());

            mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Protocol::Shared), (name + Protocol::MappingSuffix).c_str());
            request = CreateEventW(nullptr, FALSE, FALSE, (name + Protocol::RequestSuffix).c_str());
            response = CreateEventW(nullptr, FALSE, FALSE, (name + Protocol::ResponseSuffix).c_str());
            if (!mapping || !request || !response)
                return false;

            shared = static_cast<Protocol::Shared*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Protocol::Shared)));
            if (!shared)
                return false;

            std::memset(shared, 0, sizeof(Protocol::Shared));
            serial = 0;
            shared->ResponseSerial = UINT32_MAX;
            shared->Version = Protocol::Version;
            shared->Trace.compact = compact ? 1u : 0u;
            shared->GameProcessId = GetCurrentProcessId();
            shared->AdapterLuidLow = luid.LowPart;
            shared->AdapterLuidHigh = luid.HighPart;
            wcsncpy_s(shared->GameDirectory, GetExeModulePath().wstring().c_str(), _TRUNCATE);
            wcsncpy_s(shared->PluginsDirectory, exe.parent_path().wstring().c_str(), _TRUNCATE);
            wcsncpy_s(shared->LogPath, FusionLog::PathFor("UpscalerHelper").wstring().c_str(), _TRUNCATE);

            // The helper ends with the game
            job = CreateJobObjectW(nullptr, nullptr);
            if (job)
            {
                JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
                limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
                SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
            }

            auto commandLine = L"\"" + exe.wstring() + L"\" " + Protocol::ArgumentName + L" " + name;
            STARTUPINFOW startup{ sizeof(startup) };
            PROCESS_INFORMATION info{};
            if (!CreateProcessW(exe.c_str(), commandLine.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr,
                exe.parent_path().c_str(), &startup, &info))
                return false;

            if (job)
                AssignProcessToJobObject(job, info.hProcess);
            ResumeThread(info.hThread);
            CloseHandle(info.hThread);
            process = info.hProcess;
            return true;
        }

        // Returns true once the helper answered its start
        bool PollStarted(bool& ok)
        {
            ok = false;
            if (WaitForSingleObject(process, 0) != WAIT_TIMEOUT) return true;
            const auto answer = shared->ResponseFor(0);
            if (answer == Protocol::Status::Pending) return false;
            ok = answer == Protocol::Status::Ok;
            return true;
        }

        // A request posted without waiting for its answer, which comes before the next one is written
        bool pending = false;

        void Post(Protocol::Command command)
        {
            serial = Protocol::NextRequest(serial);
            shared->PublishRequest(command, serial);
            SetEvent(request);
            pending = true;
        }

        enum class Answer { Ok, Failed, None };

        // The answer to the last request, None when the helper didn't give it in time or exited
        Answer Collect(DWORD timeout)
        {
            // A timeout leaves the request outstanding, including a zero-time
            // configuration poll. Never overwrite a packet still in use.
            if (!pending) return Answer::None;
            const auto start = GetTickCount64();
            HANDLE handles[] = { process, response };
            for (;;)
            {
                const auto answer = shared->ResponseFor(serial);
                if (answer != Protocol::Status::Pending)
                {
                    if (WaitForSingleObject(process, 0) != WAIT_TIMEOUT) return Answer::None;
                    pending = false;
                    return answer == Protocol::Status::Ok ? Answer::Ok : Answer::Failed;
                }

                const auto elapsed = GetTickCount64() - start;
                if (elapsed >= timeout) return Answer::None;
                const DWORD slice = (std::min)(timeout - static_cast<DWORD>(elapsed), 50ul);
                const auto wait = WaitForMultipleObjects(2, handles, FALSE, slice);
                if (wait != WAIT_OBJECT_0 + 1 && wait != WAIT_TIMEOUT) return Answer::None;
            }
        }

        bool Request(Protocol::Command command, DWORD timeout)
        {
            // The helper reads a request's parameters before it answers: they can be written once it did
            if (pending && Collect(timeout) == Answer::None)
                return false;
            Post(command);
            return Collect(timeout) == Answer::Ok;
        }

        // graceful: ask the helper to release everything first, not while the game is being unloaded
        void Stop(bool graceful)
        {
            if (graceful && shared && process && WaitForSingleObject(process, 0) == WAIT_TIMEOUT)
                Request(Protocol::Command::Shutdown, 500);
            if (process)
                CloseHandle(process);
            if (job)
                CloseHandle(job);
            process = job = nullptr;
        }

        // Before the helper is started again: its shared memory and events go with it
        void Close()
        {
            if (shared)
                UnmapViewOfFile(shared);
            for (auto handle : { mapping, request, response })
                if (handle)
                    CloseHandle(handle);
            shared = nullptr;
            mapping = request = response = nullptr;
            pending = false;
        }
    };

    // ---------------------------------------------------------------------------------------------

    enum class State
    {
        Idle, Starting, Ready, Retiring, Failed
    };

    // Render thread; read by the menus on the main thread too
    std::atomic<State> state = State::Idle;
    uint64_t startedAt = 0; // GetTickCount64 when the helper was started, for the log
    DXVKBridge dxvkBridge;
    D3D12Bridge d3d12Bridge;
    Bridge* bridge = nullptr;
    HelperProcess helper;
    std::atomic<bool> dlssAvailable = false;
    std::atomic<bool> fsrAvailable = false;
    std::atomic<bool> dxrAvailable = false;
    std::atomic<bool> frameGenerationAvailable = false;
    std::atomic<uint32_t> generation = 0;
    std::atomic<Upscaler::ScenePublisher> publishRayTracingScene = nullptr;
    std::atomic<bool> debugRayTracingScene = false;

    uint32_t configuredBackend = 0;
    uint32_t configuredMaxWidth = 0;
    uint32_t configuredMaxHeight = 0;
    uint32_t configuredOutputWidth = 0;
    uint32_t configuredOutputHeight = 0;
    uint32_t configuredPreset = 0;
    float configuredNrScale = 1.0f;
    uint32_t configuredFlags = 0;
    HWND configuredWindow = nullptr;
    RenderScene::DxrRetry dxrRetry;
    RenderScene::GpuFailureRecovery gpuRecovery;
    // Survives Lost(), independently of temporary transfer failures.
    bool retryWithoutDxr = false;
    bool retriedDxrStartup = false;
    bool compactDxrStartup = false;
    bool firstEvaluation = false;
    bool firstDxrPending = false;
    constexpr DWORD StartupEvaluateTimeout = 8000;
    bool lastPrepared = false;
    bool rtGlassCopySubmitted = false;
    bool rtCopySubmitted = false;
    bool configureFailed = false;
    // A failed request falls back until the next configuration attempt.
    uint64_t retryConfigureAt = 0;
    uint32_t configureRetries = 0;
    uint64_t configureStart = 0;
    bool configuring = false;
    bool draining = false;
    // Both posting and completing a configuration can happen between the
    // scene timestamps. Keep that fact until the render thread closes them.
    bool sceneTimingInterrupted = false;
    uint32_t restarts = 0;
    uint32_t successfulEvaluations = 0;
    // Wine without the game's semaphores: the helper answers once its GPU work is done, which it waits up to 2 s for
    constexpr DWORD CpuSyncTimeout = 2500;
    uint64_t fenceValue = 0;
    uint32_t uploadedEnvironmentFrame = 0;
    Protocol::Command pendingCommand = Protocol::Command::None;

    // Frame generation: FrameId of the frames the helper prepared, Generate is asked once for the last one
    bool generationFailed = false;
    uint64_t generationRetryAt = 0;
    uint64_t frameId = 0;
    uint64_t preparedFrameId = 0;      // 0: this frame was not prepared
    int64_t preparedSince = 0;         // host clock at the matching Evaluate
    Protocol::GenerationRequests generationRequests;
    bool preparedReset = false;
    bool generatedReset = false;       // the last Generate had nothing to interpolate from
    uint64_t generatedValue = 0;       // the helper signals it once the frame posted by PostGenerate is generated; 0 when none waits

    // Presentation by the helper (ConfigureFlags::HelperPresent): its child window over the game's window, until the next
    // configuration; presentFailed until then once a Present failed
    HWND presentWindow = nullptr;
    bool presentFailed = false;
    uint64_t presentedValue = 0;       // the helper signals it once the frame posted last by PostPresent is copied out
    bool hideSent = false;             // Hide asked for since the last PostPresent

    std::filesystem::path HelperPath()
    {
        return GetThisModulePath() / L"GTAIV.EFLC.FusionFix.exe";
    }

    void Fail()
    {
        sceneTimingInterrupted = true;
        state = State::Failed;
        dlssAvailable = false;
        fsrAvailable = false;
        dxrAvailable = false;
        frameGenerationAvailable = false;
        ++generation;
        helper.Stop(true);
        helper.Close();
    }

    // The helper exited while it worked: it is started again, a few times, and the upscaler stays offered meanwhile.
    // Without this the choice vanished from the menu until the game was restarted.
    void Lost()
    {
        sceneTimingInterrupted = true;
        // The process has exited. Any handles already duplicated by a
        // partial Configure still belong to the game, even without a reply.
        if (configuring && helper.shared) CloseSharedHandles(*helper.shared, !bridge->wine);
        configuring = draining = false;
        bridge->SignalFromCpu(fenceValue);
        if (!bridge->ReleaseImports())
        {
            state = State::Retiring;
            return;
        }
        // Apply this only after a confirmed exit, for both CPU and GPU synchronization.
        DWORD exitCode = 0;
        const bool hasExitCode = GetExitCodeProcess(helper.process, &exitCode) != FALSE;
        if (hasExitCode) Log("Helper process exit code 0x%08lX", exitCode);
        else Log("Cannot read helper process exit code (error %lu)", GetLastError());
        generatedValue = 0;
        presentWindow = nullptr;
        using Recovery = RenderScene::GpuFailureRecovery::Action;
        const bool withDxr = configuredBackend && (configuredFlags & Protocol::ConfigureFlags::RayTracingScene);
        const auto recovery = hasExitCode && exitCode == ERROR_DEVICE_NOT_AVAILABLE
            ? gpuRecovery.Failed(GetTickCount64(), withDxr) : Recovery::Restart;
        if (recovery == Recovery::Stop || restarts >= 3)
        {
            Log("Helper restart limit reached after %s", recovery == Recovery::Stop ? "repeated GPU failures" : "repeated exits");
            Fail();
            return;
        }
        ++restarts;
        // Reflections can be enabled after a lighting-only startup. The
        // compiler marker remains valid even between two Evaluate requests.
        if (recovery == Recovery::RestartWithoutDxr)
        {
            retryWithoutDxr = true;
            Log("Repeated GPU failures with DXR active. Restarting without DXR for this session");
        }
        else if (firstDxrPending || (helper.shared && helper.shared->Trace.building))
        {
            // An abort while creating a full trace PSO cannot reach the in-process
            // fallback. Never try that shader again in this session.
            if (hasExitCode && helper.shared && helper.shared->Trace.RetryCompact(exitCode,retriedDxrStartup))
            {
                retriedDxrStartup = compactDxrStartup = true;
                Log("Helper exited while creating a full reflection pipeline. Retrying once with compact DXR reflections");
            }
            else if (!retriedDxrStartup && helper.shared && helper.shared->Progress == Protocol::EvaluateStage::Lighting &&
                hasExitCode && exitCode == ERROR_TIMEOUT)
            {
                retriedDxrStartup = true;
                Log("Initial DXR lighting setup timed out. Retrying once with DXR");
            }
            else
            {
                retryWithoutDxr = true;
                Log("Helper lost during DXR startup. Restarting without DXR for this session");
            }
        }

        if (withDxr && !retryWithoutDxr && gpuRecovery.UseExactCounts())
            Log("DXR recovery: requesting exact TLAS counts and motion-only refits for this session");
        firstDxrPending = false;
        Log("The helper exited, starting it again");
        // The next process truncates its log. Retain the last failed session.
        if (helper.shared)
            MoveFileExW(helper.shared->LogPath, FusionLog::PathFor("UpscalerHelperPrevious").c_str(), MOVEFILE_REPLACE_EXISTING);
        helper.Stop(false);
        helper.Close();
        if (dxvkBridge.deviceLost)
        {
            Fail();
            return;
        }
        configuredBackend = 0;
        configureFailed = false;
        retryConfigureAt = 0;
        successfulEvaluations = 0;
        generationFailed = false;
        preparedFrameId = 0;
        generatedValue = 0;
        presentWindow = nullptr;    // went with the helper
        presentedValue = 0;
        if (!helper.Start(HelperPath(), bridge->luid, compactDxrStartup))
        {
            Log("The helper could not be started: error %lu", GetLastError());
            helper.Stop(false);
            Fail();
            return;
        }
        state = State::Starting;
        startedAt = GetTickCount64();
    }

    const char* CommandName(Protocol::Command command)
    {
        return command == Protocol::Command::Generate ? "Generate" : command == Protocol::Command::Present ? "Present" :
            command == Protocol::Command::Hide ? "Hide" : "Evaluate";
    }

    // No answer in time from a helper that still runs. Keep trying at a slower rate after repeated timeouts so
    // a temporary stall cannot leave both the upscaler and DXR off for the rest of the session.
    void ScheduleRetry()
    {
        sceneTimingInterrupted = true;
        configureFailed = true;
        dxrRetry.Interrupted();
        generatedValue = 0;
        preparedFrameId = 0;
        successfulEvaluations = 0;
        if (dxvkBridge.deviceLost) return;
        const auto now = GetTickCount64();
        if (configureRetries < 5)
        {
            ++configureRetries;
            retryConfigureAt = now + 2000;
            Log("Configuration retry scheduled in 2 s (%u of 5)", configureRetries);
        }
        else
        {
            retryConfigureAt = now + 15000;
            static uint64_t nextReport = 0;
            if (now >= nextReport)
            {
                Log("Helper is still unresponsive; retrying the configuration in 15 s");
                nextReport = now + 60000;
            }
        }
    }

    // A pacing reset can arrive between Evaluate and the HUD capture.
    // Recheck both the ID and elapsed time after either path submits its inputs.
    void SetGenerationRequest(Protocol::Shared& shared, uint64_t id, float maxLuminance)
    {
        shared.FrameId = id;
        shared.MaxLuminance = maxLuminance;
        generatedReset = generationRequests.Submit(id,preparedReset,Timing::Now(),Win32FrameClock::Frequency());
        shared.GenerateReset = generatedReset;
    }

    void RetryGeneration()
    {
        generationFailed = true;
        generationRetryAt = GetTickCount64() + 2000;
        generationRequests = {};
        generatedValue = 0;
        lastPrepared = false;
    }

    void EvaluationSucceeded()
    {
        // The helper may be upscaling while it builds the scene and compiles
        // DXR pipelines. Keep dependent output waits off the GPU until ready.
        firstEvaluation = firstDxrPending && helper.shared->Progress == Protocol::EvaluateStage::FinishWithoutScene;
        firstDxrPending = false;
        if (!helper.shared->DXRAvailable) dxrAvailable = false;
        else if (dxrRetry.Evaluated(dxrRetry.Suppressed() ? GetTickCount64() : 0,
            (helper.shared->Flags & Protocol::ConfigureFlags::RayTracingReflections) != 0))
            Log("Stable upscaling after a transfer failure, retrying DXR");
        lastPrepared = helper.shared->Prepared != 0;
        // The helper can also detect a missed generation. Collect its actual
        // reset before deciding whether to display the interpolated image.
        preparedReset = helper.shared->GenerateReset != 0;
        if (helper.shared->HudLess && !lastPrepared)
            RetryGeneration();
        // Do not reset the retry count just for a successful Configure: the following Evaluate can still stall.
        if ((configureRetries || restarts) && ++successfulEvaluations >= 60)
        {
            restarts = configureRetries = 0;
            successfulEvaluations = 0;
        }
    }

    void CommandSucceeded()
    {
        if (pendingCommand == Protocol::Command::Evaluate)
            EvaluationSucceeded();
        else if (pendingCommand == Protocol::Command::Generate)
            generatedReset = generatedReset || helper.shared->GenerateReset != 0;
        else if (pendingCommand == Protocol::Command::Present && helper.shared->PresentGenerate && !helper.shared->GenerationAccepted)
            RetryGeneration();
    }

    // An epoch change drains the scene fences and retires the old meshes and
    // textures. Extend only a still-pending reset, once, within the startup
    // budget. The asynchronous path reserves its last two seconds for recovery.
    HelperProcess::Answer CollectEvaluation(DWORD& budget, DWORD reserve)
    {
        auto answer = helper.Collect(budget - reserve);
        if (answer == HelperProcess::Answer::None && budget < StartupEvaluateTimeout &&
            helper.shared->Progress == Protocol::EvaluateStage::SceneReset &&
            WaitForSingleObject(helper.process, 0) == WAIT_TIMEOUT)
        {
            const DWORD remaining = StartupEvaluateTimeout - budget;
            budget = StartupEvaluateTimeout;
            Log("Evaluate frame %llu waiting for scene reset, allowing %lu ms", helper.shared->FrameId, budget);
            return helper.Collect(remaining);
        }
        return answer;
    }

    // The request posted last without waiting is answered before anything else is written. The answer came long
    // ago, the helper answers once its GPU work is submitted. False: nothing can be asked of the helper now.
    bool CollectPending(bool sceneReset = false)
    {
        // A failed DXVK copy can leave an outstanding Evaluate when
        // PresentedByGame tries to hide the helper. Update owns shutdown.
        if (configuring || draining || dxvkBridge.deviceLost)
            return false;
        if (!helper.pending)
            return true;

        Timing::Scope timed(Upscaler::TimingPart::Collect);
        constexpr DWORD recovery = 2000;
        static_assert(CpuSyncTimeout > recovery && StartupEvaluateTimeout >= CpuSyncTimeout);
        const bool evaluating = pendingCommand == Protocol::Command::Evaluate;
        DWORD budget = evaluating && (firstEvaluation || sceneReset) ? StartupEvaluateTimeout : CpuSyncTimeout;
        auto answer = evaluating ? CollectEvaluation(budget, recovery) : helper.Collect(budget - recovery);
        if (answer == HelperProcess::Answer::Ok)
        {
            CommandSucceeded();
            return true;
        }

        static uint32_t reported = 0;
        bool exited = WaitForSingleObject(helper.process, 0) == WAIT_OBJECT_0;
        if (Report(reported))
            Log("%s %s%s", CommandName(pendingCommand), answer == HelperProcess::Answer::None ? "got no answer" : "failed", exited ? ", the helper exited" : "");
        if (pendingCommand == Protocol::Command::Evaluate && answer == HelperProcess::Answer::None)
        {
            auto& s = *helper.shared;
            const char* stage = "pending";
            using Stage = Protocol::EvaluateStage;
            switch (s.Progress)
            {
            case Stage::Scene: stage = "scene update"; break;
            case Stage::SceneReset: stage = "scene reset"; break;
            case Stage::BeginFrame: stage = "begin frame"; break;
            case Stage::Lighting: stage = "DXR and inputs"; break;
            case Stage::BackendWithScreen: stage = "upscaler with pending screen effects"; break;
            case Stage::SubmitWithScreen: stage = "submit with pending screen effects"; break;
            case Stage::Backend: stage = "upscaler"; break;
            case Stage::Submit: stage = "submit"; break;
            case Stage::Finish: stage = "finish"; break;
            case Stage::FinishWithoutScene: stage = "waiting for scene"; break;
            default: break;
            }
            Log("Evaluate frame %llu stalled at %s, request %u response %u, input %llu output %llu",
                s.FrameId, stage, s.ReadRequest(), s.ReadResponse(), s.WaitValue, s.SignalValue);
        }
        // A slow producer can still write the output. Only Lost() may release its waits after exit.
        if (exited)
        {
            Lost();
            return false;
        }
        if (answer == HelperProcess::Answer::None)
        {
            // The render thread itself can block behind an outstanding output copy, so do not
            // depend on a later frame to retire a producer that never responds.
            auto late = helper.Collect(recovery);
            if (late == HelperProcess::Answer::None)
            {
                // Collect also returns None on process exit. Do not report
                // the entire time budget when the producer died mid-wait.
                if (WaitForSingleObject(helper.process, 0) != WAIT_OBJECT_0)
                {
                    Log("%s timed out after %lu ms", CommandName(pendingCommand), budget);
                    TerminateProcess(helper.process, ERROR_TIMEOUT);
                }
                state = State::Retiring;
                if (WaitForSingleObject(helper.process, 2000) == WAIT_OBJECT_0) Lost();
                return false;
            }
            if (late == HelperProcess::Answer::Ok)
            {
                CommandSucceeded();
                return true;
            }
        }
        successfulEvaluations = 0;
        // A failed Generate leaves the upscaler working, a failed Hide too
        firstDxrPending = false;
        if (pendingCommand == Protocol::Command::Hide)
            ;
        else if (pendingCommand == Protocol::Command::Generate)
            RetryGeneration();
        else if (pendingCommand == Protocol::Command::Present)
            presentFailed = true;
        else
        {
            ScheduleRetry();
            return false;
        }
        return true;
    }

    // After collecting the last request, retire the game side of either
    // a configuration change or a switch to local rendering. Never wait
    // on the render thread for the remaining GPU copies.
    bool PrepareConfiguration()
    {
        sceneTimingInterrupted = true;
        if (!bridge->ReleaseImports()) return false;
        fenceValue = presentedValue = 0;
        uploadedEnvironmentFrame = 0;
        generationRequests = {};
        preparedFrameId = generatedValue = 0;
        presentWindow = nullptr;
        hideSent = presentFailed = lastPrepared = false;
        firstEvaluation = firstDxrPending = false;
        rtGlassCopySubmitted = rtCopySubmitted = false;
        configureFailed = true;
        auto& shared = *helper.shared;
        for (auto& handle : shared.TextureHandles) handle = 0;
        shared.InputFenceHandle = shared.OutputFenceHandle = shared.PresentFenceHandle = 0;
        shared.ChildWindow = 0;
        return true;
    }

    void PostConfiguration()
    {
        auto& shared = *helper.shared;
        configuredBackend = static_cast<uint32_t>(shared.ConfigureBackend);
        configuredMaxWidth = shared.MaxWidth;
        configuredMaxHeight = shared.MaxHeight;
        configuredOutputWidth = shared.OutputWidth;
        configuredOutputHeight = shared.OutputHeight;
        configuredPreset = shared.DLSSPreset;
        configuredNrScale = shared.NeuralRendering.Scale;
        configuredFlags = shared.Flags;
        configuredWindow = reinterpret_cast<HWND>(shared.PresentWindow);
        if (shared.ConfigureBackend != Protocol::Backend::None && bridge->PrepareGameFence(shared, helper.process))
            shared.Flags |= Protocol::ConfigureFlags::GameFence;
        // A failed export can fall back to CPU synchronization only on
        // a live device. Shutdown closes any handles duplicated into the helper.
        if (dxvkBridge.deviceLost) return;
        configureStart = GetTickCount64();
        configuring = true;
        helper.Post(Protocol::Command::Configure);
    }

    // A timed-out request retains exclusive use of the shared packet until acknowledged or retired.
    void PollConfiguration()
    {
        sceneTimingInterrupted = true;
        const auto answer = helper.Collect(0);
        if (answer == HelperProcess::Answer::None)
        {
            if (WaitForSingleObject(helper.process, 0) == WAIT_OBJECT_0)
            {
                Lost();
                return;
            }
            const auto now = GetTickCount64();
            if ((configuring && now - configureStart >= 15000) || (draining && now >= retryConfigureAt))
            {
                Log("Retiring unresponsive helper");
                if (TerminateProcess(helper.process, ERROR_TIMEOUT))
                {
                    state = State::Retiring;
                }
                else if (WaitForSingleObject(helper.process, 0) == WAIT_OBJECT_0)
                    Lost();
                else
                    Fail();
            }
            return;
        }
        if (draining)
        {
            draining = false;
            return;
        }
        configuring = false;
        auto& shared = *helper.shared;
        if (answer != HelperProcess::Answer::Ok)
        {
            // OpenGameFence consumed the helper-owned handles before any Configure failure.
            CloseSharedHandles(shared);
            if (configuredFlags & Protocol::ConfigureFlags::RayTracingReflections) dxrRetry.Failed(GetTickCount64());
            Log("Configure failed: %s", shared.Message);
            ScheduleRetry();
            return;
        }
        if (!configuredBackend)
        {
            configureFailed = generationFailed = false;
            retryConfigureAt = 0;
            dxrRetry = {};
            Log("Local rendering, helper resources released in %llu ms", GetTickCount64() - configureStart);
            return;
        }
        const auto flags = configuredFlags;
        const auto outputWidth = configuredOutputWidth, outputHeight = configuredOutputHeight;
        bridge->gameFence = (shared.Flags & Protocol::ConfigureFlags::GameFence) != 0;
        if (bridge->wine)
            Log("Synchronization: %s", bridge->gameFence ? "the game's semaphore, on the GPU" : "on the CPU");
        if ((flags & Protocol::ConfigureFlags::FrameGeneration) && !(shared.Flags & Protocol::ConfigureFlags::FrameGeneration))
            Log("Frame generation could not be set up, the upscaler works without it");
        else if ((flags & Protocol::ConfigureFlags::OwnInterpolation) && !(shared.Flags & Protocol::ConfigureFlags::OwnInterpolation))
            Log("Own interpolation unavailable, using stock frame generation");
        if ((flags & Protocol::ConfigureFlags::NeuralRendering) && !(shared.Flags & Protocol::ConfigureFlags::NeuralRendering))
            Log("Neural rendering (DLSSNR-AMD) could not be set up, running without it");
        if ((flags & Protocol::ConfigureFlags::HelperPresent) && !(shared.Flags & Protocol::ConfigureFlags::HelperPresent))
            Log("The helper could not set up its presentation, the game presents");
        else if ((flags & Protocol::ConfigureFlags::AmdPacing) && !(shared.Flags & Protocol::ConfigureFlags::AmdPacing))
            Log("AMD's frame generation swap chain could not be set up: the helper paces the frames itself");
        if (!bridge->Import(shared, configuredMaxWidth, configuredMaxHeight, outputWidth, outputHeight))
        {
            if (!dxvkBridge.deviceLost && (flags & Protocol::ConfigureFlags::RayTracingReflections))
                dxrRetry.Failed(GetTickCount64());
            Log("Configure %ux%u -> %ux%u: the shared resources could not be imported", configuredMaxWidth, configuredMaxHeight, outputWidth, outputHeight);
            ScheduleRetry();
            return;
        }
        if ((flags & Protocol::ConfigureFlags::RayTracingReflections) && !(shared.Flags & Protocol::ConfigureFlags::RayTracingReflections))
        {
            // The helper could only allocate the upscaler. Keep that working
            // configuration until the retry, without an extra round trip.
            configuredFlags &= ~Protocol::ConfigureFlags::RayTargets;
            dxrRetry.Failed(GetTickCount64());
            Log("DXR targets unavailable, keeping the upscaler until retry");
        }
        if (shared.Flags & Protocol::ConfigureFlags::HelperPresent)
            presentWindow = reinterpret_cast<HWND>(shared.ChildWindow);
        Log("Configured %ux%u -> %ux%u in %llu ms: %s", configuredMaxWidth, configuredMaxHeight, outputWidth, outputHeight,
            GetTickCount64() - configureStart, shared.Message);

        configureFailed = false;
        generationFailed = false;
        retryConfigureAt = 0;
        firstDxrPending = false;
        firstEvaluation = retryWithoutDxr || (shared.Flags & Protocol::ConfigureFlags::RayTracingReflections) != 0;
        fenceValue = 0;
    }

    void Post(Protocol::Command command)
    {
        helper.Post(command);
        pendingCommand = command;
    }
}

export namespace Upscaler
{
    void SetRayTracingScenePublisher(ScenePublisher publish, bool debugSceneLog)
    {
        debugRayTracingScene.store(debugSceneLog);
        publishRayTracingScene.store(publish);
    }

    enum class Backend : uint32_t
    {
        DLSS = static_cast<uint32_t>(Protocol::Backend::DLSS),
        FSR = static_cast<uint32_t>(Protocol::Backend::FSR),
        Native = static_cast<uint32_t>(Protocol::Backend::Native),
    };

    struct Frame
    {
        IDirect3DTexture9* Color = nullptr;
        IDirect3DTexture9* Depth = nullptr;   // R32F, standard [0, 1] depth
        IDirect3DTexture9* Motion = nullptr;  // G16R16F, previous - current in texture coordinates
        bool PartialMotion = false;          // object motion unavailable or incomplete
        IDirect3DTexture9* Reactive = nullptr; // R16F, optional
        IDirect3DTexture9* Output = nullptr;  // A16B16G16R16F
        IDirect3DTexture9* RtNormal = nullptr;     // A8R8G8B8 (_DEFERRED_GBUFFER_1_), optional
        uint32_t RtFeatures = 0, RtWaterModes = 0; // configuration, independent of this frame's guide textures
        IDirect3DTexture9* RtWater = nullptr;
        IDirect3DTexture9* RtEnvironment = nullptr;
        uint32_t EnvironmentFrame = 0;
        float EnvironmentView[8]{};
        IDirect3DTexture9* RtMaterial = nullptr;
        IDirect3DTexture9* RtDiffuse = nullptr;
        IDirect3DTexture9* RtSpecular = nullptr;   // A8R8G8B8 (_DEFERRED_GBUFFER_2_), optional
        bool CopyReflections = false;
        bool RtChangesColor = false;
        IDirect3DTexture9* RtReflection = nullptr; // A16B16G16R16F output from helper, optional
        IDirect3DTexture9* RtGlassReflection = nullptr; // half render size output from helper, optional
        IDirect3DTexture9* RtGlassSceneColor = nullptr; // lit opaque HDR scene, optional
        IDirect3DTexture9* RtSsr = nullptr;        // A16B16G16R16F half-res SSR coverage guide, optional
        uint32_t Width = 0;           // render size of the inputs
        uint32_t Height = 0;
        uint32_t OutputWidth = 0;     // size of Output, 0 for the render size
        uint32_t OutputHeight = 0;
        // Dynamic resolution (FSR): the inputs are shared at MaxWidth x MaxHeight and this frame renders at
        // Width x Height (no larger), the helper's context kept across sizes. 0 max = the render size.
        bool EnhancedInputs = false;
        bool MotionRepair = false;
        bool DynamicResolution = false;
        uint32_t MaxWidth = 0;
        uint32_t MaxHeight = 0;
        float JitterX = 0.0f;
        float JitterY = 0.0f;
        float CameraNear = 0.1f;
        float CameraFar = 1000.0f;
        float CameraFovY = 1.0f;
        float FrameTimeMs = 16.6f;
        float Sharpness = 0.0f;
        uint32_t DLSSPreset = 0;
        bool Reset = false;
        bool SceneChanged = false;       // Output: the scene publisher detected a temporal cut.
        // Frame generation: prepared with this frame's depth and motion vectors, Generate follows
        bool FrameGeneration = false;
        bool NeuralRendering = false;
        UpscalerProtocol::NeuralRenderingParams NeuralRenderingParams{};
        bool ResetGeneration = false;     // the display transfer changed after the last frame
        bool HighDynamicRange = false;    // the frame given to Generate is scRGB
        bool HudLess = false;             // Generate of this frame comes with the frame before the HUD
        bool AsyncGeneration = false;     // Generate on the helper's compute queue
        HWND PresentWindow = nullptr;     // the game's window, for HelperPresent
        bool AmdPacing = false;           // with HelperPresent and FrameGeneration: AMD's swap chain generates and paces the frames
        float CameraPosition[3]{};        // world space
        float CameraUp[3]{};
        float CameraRight[3]{};
        float CameraForward[3]{};
        RenderScene::CasterMotion Caster{};
    };

    // Check this before querying the swap chain. The Wine bridge shares
    // two semaphores and has no separate presentation fence or child window.
    bool SupportsHelperPresentation()
    {
        return bridge && !bridge->wine;
    }

    bool IsAvailable(Backend backend)
    {
        if (backend == Backend::Native)
            return state == State::Ready && dxrAvailable.load() && publishRayTracingScene.load() != nullptr;
        return backend == Backend::DLSS ? dlssAvailable.load() : fsrAvailable.load();
    }

    bool RayTracingAvailableAndRequested()
    {
        return IsAvailable(Backend::Native) && RayTracingRequested && RayTracingRequested();
    }

    // The helper has started or failed to: IsAvailable won't change on its own any more
    bool IsSettled()
    {
        return state == State::Ready || state == State::Failed;
    }

    // Available, or may still be: the helper is starting, or has not been started yet and its file is there. DLAA or
    // FSR stays chosen and the scene is sized for it meanwhile, so no device reset follows once the helper answers.
    bool MayBeAvailable(Backend backend)
    {
        if (IsSettled())
            return IsAvailable(backend);
        static const bool helperPresent = std::filesystem::exists(HelperPath());
        return helperPresent;
    }

    // Changes whenever the availability does
    uint32_t Generation()
    {
        return generation.load();
    }

    bool IsDxvkDeviceLost() { return dxvkBridge.deviceLost.load(); }

    // Called once at the scene boundary. Update can poll the helper on
    // either side of that boundary, depending on event registration order.
    bool ConsumeSceneTimingInterruption()
    {
        return std::exchange(sceneTimingInterrupted, false) || (state == State::Ready && (configuring || draining));
    }

    // Render thread, every frame: starts the helper once the device is known
    void Update()
    {
        if (IsDxvkDeviceLost())
        {
            if (state != State::Failed) Fail();
            return;
        }
        if (state == State::Retiring)
        {
            if (WaitForSingleObject(helper.process, 0) == WAIT_OBJECT_0)
                Lost();
            return;
        }
        // An idle helper can exit between requests, leaving nobody to
        // signal a newly submitted GPU wait.
        if (state == State::Ready && !helper.pending && WaitForSingleObject(helper.process, 0) == WAIT_OBJECT_0)
        {
            Lost();
            return;
        }
        if (state == State::Ready && (configuring || draining))
            PollConfiguration();
        if (state == State::Idle)
        {
            auto device = RageDirect3DDevice9::GetRuntimeDevice();
            if (!device)
                return;

            state = State::Failed;
            if (!std::filesystem::exists(HelperPath()))
                return;

            // DXVK or D3D9on12: the D3D9 runtime itself can't share its textures with D3D12
            if (dxvkBridge.Init(device))
                bridge = &dxvkBridge;
            else if (IsDxvkDeviceLost())
                return;
            else if (d3d12Bridge.Init(device))
                bridge = &d3d12Bridge;
            else
            {
                Log("Neither DXVK nor D3D9on12 could share textures with the helper");
                return;
            }
            Log("%s, GPU vendor %04x%s", bridge == &dxvkBridge ? "DXVK" : "D3D9on12", bridge->vendorId, bridge->wine ? ", Wine" : "");

            MoveFileExW(FusionLog::PathFor("UpscalerHelper").c_str(), FusionLog::PathFor("UpscalerHelperPreviousRun").c_str(),
                MOVEFILE_REPLACE_EXISTING);
            if (!helper.Start(HelperPath(), bridge->luid, compactDxrStartup))
            {
                Log("The helper could not be started: error %lu", GetLastError());
                helper.Stop(false);
                helper.Close();
                return;
            }
            state = State::Starting;
            startedAt = GetTickCount64();
        }

        if (state == State::Starting)
        {
            bool ok = false;
            if (!helper.PollStarted(ok))
            {
                if (GetTickCount64() - startedAt > 30000 && TerminateProcess(helper.process, ERROR_TIMEOUT))
                    startedAt = GetTickCount64();
                return;
            }
            if (!ok)
            {
                Log("The helper failed to start: %s", helper.shared ? helper.shared->Message : "");
                Fail();
                return;
            }
            Log("Helper started in %llu ms: %s", GetTickCount64() - startedAt, helper.shared->Message);
            dlssAvailable = helper.shared->DLSSAvailable != 0;
            fsrAvailable = helper.shared->FSRAvailable != 0;
            dxrAvailable = !retryWithoutDxr && helper.shared->DXRAvailable != 0;
            frameGenerationAvailable = helper.shared->FrameGenerationAvailable != 0;
            state = State::Ready;
            ++generation;
        }
    }

    // A valid scene switched to local AA with no native DXR. Keep the
    // process and adapter capabilities available for the next selection.
    void ReleaseConfiguration()
    {
        if (state != State::Ready || !configuredBackend || configuring || draining || IsDxvkDeviceLost()) return;
        // The last Evaluate may still own a GPU wait. Keep its bounded
        // response and process-exit handling even when AA is switched off.
        if (!CollectPending() || !PrepareConfiguration()) return;
        if (auto publish = publishRayTracingScene.load()) publish(Generation(), false, 0, false);
        auto& shared = *helper.shared;
        shared.ConfigureBackend = Protocol::Backend::None;
        shared.Width = shared.Height = shared.MaxWidth = shared.MaxHeight = 0;
        shared.OutputWidth = shared.OutputHeight = shared.DLSSPreset = 0;
        shared.Flags = 0;
        shared.PresentWindow = 0;
        PostConfiguration();
    }

    // Render thread: upscales Frame.Color into Frame.Output, false leaves Output untouched
    bool Evaluate(Backend backend, Frame& frame)
    {
        frame.SceneChanged = false;
        Timing::pendingPresent=0;
        Timing::exchange=0;
        // The manual pair can still be waiting at a draw in the next frame.
        // Count collection, input transfers and scene publication against
        // its lifetime even when camera profiling is disabled.
        const bool profileCamera = Timing::enabled && Timing::profileCamera;
        const int64_t evaluateStart = (frame.HudLess || profileCamera) ? Timing::Now() : 0;
        const int64_t startCamera = profileCamera ? evaluateStart : 0;
        Timing::NextFrame();
        Timing::Scope timed(TimingPart::Evaluate);
        preparedFrameId = 0;
        rtGlassCopySubmitted = rtCopySubmitted = false;
        if (state != State::Ready || IsDxvkDeviceLost() || !IsAvailable(backend) || !frame.Color || !frame.Depth || !frame.Motion || !frame.Output)
            return false;

        if (!CollectPending())
            return false;

        auto backendId = static_cast<uint32_t>(backend);
        uint32_t flags = frame.EnhancedInputs ? Protocol::ConfigureFlags::EnhancedInputs : 0u;
        if (frame.EnhancedInputs && frame.MotionRepair) flags |= Protocol::ConfigureFlags::MotionRepair;
        if (backend == Backend::DLSS)
            flags |= Protocol::ConfigureFlags::OptionalReactive;
        if (frame.DynamicResolution && backend == Backend::FSR)
            flags |= Protocol::ConfigureFlags::DynamicResolution;
        const auto publishScene = publishRayTracingScene.load();
        // Lighting and water write the scene directly. Only the reflection
        // pass needs a separate game-side destination.
        const bool wantRt = dxrAvailable.load() && publishScene && frame.RtNormal && frame.RtSpecular &&
            (!frame.CopyReflections || frame.RtReflection);
        if (backend == Backend::Native && !wantRt) return false;
        if (!retryWithoutDxr && publishScene && debugRayTracingScene.load())
            flags |= Protocol::ConfigureFlags::RayTracingSceneDebug;
        if (!wantRt || configuredBackend != backendId || frame.Width > configuredMaxWidth || frame.Height > configuredMaxHeight)
            dxrRetry = {};
        if (backend == Backend::Native && dxrRetry.Suppressed())
        {
            if (GetTickCount64() < retryConfigureAt) return false;
            dxrRetry = {};
        }
        if (wantRt && !dxrRetry.Suppressed())
            flags |= Protocol::ConfigureFlags::RayTargetsFor(frame.RtFeatures, frame.RtWaterModes);
        if (bridge->wine)
            flags |= Protocol::ConfigureFlags::Wine;
        if (frame.NeuralRendering)
            flags |= Protocol::ConfigureFlags::NeuralRendering;
        // Without HDR the frames are the 8-bit back buffer's: 8-bit textures halve what the frame generation's copies move
        if (frame.FrameGeneration && frameGenerationAvailable)
            flags |= Protocol::ConfigureFlags::FrameGeneration |
                (frame.HighDynamicRange ? Protocol::ConfigureFlags::HighDynamicRange : Protocol::ConfigureFlags::EightBitFrames) |
                (frame.AsyncGeneration ? Protocol::ConfigureFlags::AsyncGeneration : 0u) |
                (!frame.AmdPacing ? Protocol::ConfigureFlags::OwnInterpolation : 0u);
        if (frame.PresentWindow && SupportsHelperPresentation())
            flags |= Protocol::ConfigureFlags::HelperPresent | (frame.HighDynamicRange ? Protocol::ConfigureFlags::HighDynamicRange : 0u) |
                (frame.AmdPacing && (flags & Protocol::ConfigureFlags::FrameGeneration) ? Protocol::ConfigureFlags::AmdPacing : 0u);
        auto outputWidth = frame.OutputWidth ? frame.OutputWidth : frame.Width;
        auto outputHeight = frame.OutputHeight ? frame.OutputHeight : frame.Height;
        // The size the shared inputs are made at: the render size, or the largest one with dynamic resolution. Only a
        // change of it (or the backend, output, preset, flags) configures again; the render size itself varies per frame.
        auto maxWidth = (flags & Protocol::ConfigureFlags::DynamicResolution) && frame.MaxWidth >= frame.Width ? frame.MaxWidth : frame.Width;
        auto maxHeight = (flags & Protocol::ConfigureFlags::DynamicResolution) && frame.MaxHeight >= frame.Height ? frame.MaxHeight : frame.Height;
        const bool retry = retryConfigureAt && GetTickCount64() >= retryConfigureAt;
        const bool resize = configuredMaxWidth != maxWidth || configuredMaxHeight != maxHeight ||
            configuredOutputWidth != outputWidth || configuredOutputHeight != outputHeight;
        const bool preset = (backend == Backend::DLSS && configuredPreset != frame.DLSSPreset) ||
            ((flags & Protocol::ConfigureFlags::NeuralRendering) && configuredNrScale != frame.NeuralRenderingParams.Scale);
        const bool window = (flags & Protocol::ConfigureFlags::HelperPresent) && configuredWindow != frame.PresentWindow;
        const uint32_t changed = configuredFlags ^ flags;
        if (retry || configuredBackend != backendId || resize || preset || changed || window)
        {
            if (!PrepareConfiguration()) return false;
            // Log only when posting, never on a poll waiting for copies to retire.
            Log("Configure after frame %llu: backend %u -> %u, flags 0x%X (changed 0x%X), resize %d, preset change %d, window change %d, retry %d",
                frameId, configuredBackend, backendId, flags, changed, int(resize), int(preset), int(window), int(retry));
            retryConfigureAt = 0;
            auto& shared = *helper.shared;
            shared.ConfigureBackend = static_cast<Protocol::Backend>(backendId);
            shared.Width = frame.Width;
            shared.Height = frame.Height;
            shared.MaxWidth = maxWidth;
            shared.MaxHeight = maxHeight;
            shared.OutputWidth = outputWidth;
            shared.OutputHeight = outputHeight;
            shared.DLSSPreset = frame.DLSSPreset;
            shared.Flags = flags;
            shared.NeuralRendering = frame.NeuralRenderingParams;
            shared.PresentWindow = reinterpret_cast<uint64_t>(frame.PresentWindow);
            PostConfiguration();
            return false;
        }
        else if (configureFailed)
        {
            // Wait for the retry deadline or a change of configuration.
            return false;
        }

        // Keep the water targets configured while water is off screen, but skip
        // the GPU transfer when there are no other native effects to evaluate.
        if (backend == Backend::Native && !frame.RtChangesColor && !frame.CopyReflections)
            return false;

        const bool logDxrEvaluate = !fenceValue && (helper.shared->Flags & Protocol::ConfigureFlags::RayTracingReflections) != 0;
        const auto prepareInputsStart = logDxrEvaluate ? GetTickCount64() : 0;
        auto inputValue = ++fenceValue;
        auto outputValue = ++fenceValue;

        Inputs inputs{};
        inputs[static_cast<size_t>(Protocol::Texture::Color)] = frame.Color;
        inputs[static_cast<size_t>(Protocol::Texture::Depth)] = frame.Depth;
        inputs[static_cast<size_t>(Protocol::Texture::Motion)] = frame.Motion;
        constexpr auto reactiveIndex = static_cast<size_t>(Protocol::Texture::Reactive);
        if (helper.shared->TextureSizes[reactiveIndex])
            inputs[reactiveIndex] = frame.Reactive;
        const bool rtActive = wantRt && (helper.shared->Flags & Protocol::ConfigureFlags::RayTracingReflections);
        bool hasEnvironment = false;
        if (rtActive)
        {
            constexpr auto materialIndex = static_cast<size_t>(Protocol::Texture::RtMaterial);
            constexpr auto environmentIndex = static_cast<size_t>(Protocol::Texture::RtEnvironment);
            if (helper.shared->TextureSizes[materialIndex])
                inputs[materialIndex] = frame.RtMaterial;
            hasEnvironment = frame.RtEnvironment && helper.shared->TextureSizes[environmentIndex] &&
                RenderScene::ScreenGuides::UseEnvironment(frame.RtFeatures, frame.EnvironmentView[3]) &&
                RenderScene::ScreenGuides::FreshEnvironment(frame.CameraPosition, frame.EnvironmentView, frame.Reset);
            if (hasEnvironment && !Protocol::ReuseEnvironment(uploadedEnvironmentFrame, frame.EnvironmentFrame,
                frame.EnvironmentView[3], frame.Reset))
                inputs[environmentIndex] = frame.RtEnvironment;
            if (helper.shared->TextureSizes[static_cast<size_t>(Protocol::Texture::RtWater)])
                inputs[static_cast<size_t>(Protocol::Texture::RtWater)] = frame.RtWater;
            inputs[static_cast<size_t>(Protocol::Texture::RtNormal)] = frame.RtNormal;
            if (helper.shared->TextureSizes[static_cast<size_t>(Protocol::Texture::RtDiffuse)])
                inputs[static_cast<size_t>(Protocol::Texture::RtDiffuse)] = frame.RtDiffuse;
            inputs[static_cast<size_t>(Protocol::Texture::RtSpecular)] = frame.RtSpecular;
            if (helper.shared->TextureSizes[static_cast<size_t>(Protocol::Texture::RtSsr)])
                inputs[static_cast<size_t>(Protocol::Texture::RtSsr)] = frame.RtSsr;
            if (helper.shared->TextureSizes[static_cast<size_t>(Protocol::Texture::RtGlassSceneColor)])
                inputs[static_cast<size_t>(Protocol::Texture::RtGlassSceneColor)] = frame.RtGlassSceneColor;
        }
        if (startCamera && (rtActive || bridge->frameGeneration))
        {
            Timing::exchange = frameId+1;
            Timing::flushBegin = Timing::flushEnd = 0;
        }
        const auto inputStart = Timing::Start();
        const bool submittedInputs = bridge->SubmitInputs(inputs, inputValue, 0, frame.Width, frame.Height);
        const auto inputEnd = Timing::exchange ? Timing::Now() : 0;
        Timing::Add(TimingPart::InputCopies, inputStart);
        // The helper only reads this texture. On a skipped capture still
        // publish the current age and view, while bypassing both copy paths.
        uploadedEnvironmentFrame = submittedInputs && hasEnvironment ? frame.EnvironmentFrame : 0;
        if (!submittedInputs)
        {
            const bool lost = IsDxvkDeviceLost();
            if (rtActive && !lost) dxrRetry.Failed(GetTickCount64());
            static uint32_t reported = 0;
            if (lost || Report(reported))
                Log("Evaluate frame %llu: input submission failed, signal value %llu%s", frameId + 1, inputValue,
                    lost ? ", DXVK device lost, retries disabled" : "");
            ScheduleRetry();
            return false;
        }

        auto& shared = *helper.shared;
        shared.WaitValue = inputValue;
        shared.SignalValue = outputValue;
        shared.HasReactive = inputs[reactiveIndex] != nullptr;
        std::memcpy(shared.Environment, frame.EnvironmentView, sizeof(shared.Environment));
        if (!hasEnvironment) shared.Environment[3] = 0.f;
        shared.Flags = Protocol::EvaluateFlags::WithMotionCoverage(shared.Flags, frame.PartialMotion);
        shared.HasRtMaterial = inputs[static_cast<size_t>(Protocol::Texture::RtMaterial)] != nullptr;
        shared.TimingFrameId = Timing::exchange;
        shared.Prepared = 0;
        lastPrepared = false;
        shared.RenderWidth = frame.Width;
        shared.RenderHeight = frame.Height;
        shared.JitterX = frame.JitterX;
        shared.JitterY = frame.JitterY;
        shared.MotionScaleX = static_cast<float>(frame.Width);
        shared.MotionScaleY = static_cast<float>(frame.Height);
        shared.CameraNear = frame.CameraNear;
        shared.CameraFar = frame.CameraFar;
        shared.CameraFovY = frame.CameraFovY;
        shared.FrameTimeMs = frame.FrameTimeMs;
        shared.Sharpness = frame.Sharpness;
        for (int i = 0; i < 3; ++i)
        {
            shared.CameraPosition[i] = frame.CameraPosition[i];
            shared.CameraUp[i] = frame.CameraUp[i];
            shared.CameraRight[i] = frame.CameraRight[i];
            shared.CameraForward[i] = frame.CameraForward[i];
        }
        shared.Caster = frame.Caster;
        shared.NeuralRendering = frame.NeuralRenderingParams;
        shared.FrameId = ++frameId;
        if (generationFailed && GetTickCount64() >= generationRetryAt)
            generationFailed = false;
        const bool prepareGeneration = frame.HudLess && bridge->frameGeneration && !generationFailed;
        shared.HudLess = prepareGeneration;
        const auto publishStart = logDxrEvaluate ? GetTickCount64() : 0;
        const auto sceneBegin = Timing::exchange ? Timing::Now() : 0;
        const auto publication = publishScene ?
            publishScene(Generation(), (shared.Flags & Protocol::ConfigureFlags::RayTracingScene) != 0,
                shared.LocalBudgetBytes, gpuRecovery.UseExactCounts()) :
            RenderScene::ScenePublication{};
        // A late cut resets local TAA, upscaling and interpolation together.
        // Keep ordinary edits and view changes on the normal submission path.
        const bool sceneReset = publication.retirePrevious;
        frame.SceneChanged = publication.resetHistory;
        shared.Reset = frame.Reset || frame.SceneChanged;
        // Submission continuity still needs the time after those transfers.
        shared.GenerateReset = !prepareGeneration || generationRequests.NeedsReset(frameId,
            shared.Reset != 0 || frame.ResetGeneration, Timing::Now(), Win32FrameClock::Frequency());
        // Reflection textures are consumed next frame. Mirror insets and
        // refractive boundaries, however, modify the current HDR scene.
        const bool sideOutputs = backend == Backend::Native && rtActive && frame.CopyReflections &&
            !frame.RtChangesColor && frame.Color == frame.Output &&
            RayTracingOpticsVisible && !RayTracingOpticsVisible();
        shared.NativeSideOutputs = sideOutputs;
        const auto sceneEnd = Timing::exchange ? Timing::Now() : 0;
        int64_t posted=0;
        if (logDxrEvaluate)
            Log("DXR first Evaluate requested for frame %llu: prepare and submit inputs %llu ms, publish scene %llu ms",
                frameId, publishStart - prepareInputsStart, GetTickCount64() - publishStart);

        auto prepare = [&]()
        {
            if (!prepareGeneration) return;
            preparedFrameId = frameId;
            preparedSince = evaluateStart;
        };
        const auto copyOutputs = [&]()
        {
            const auto start = logDxrEvaluate ? GetTickCount64() : 0;
            Textures outputs{};
            using T = Protocol::Texture;
            if (!sideOutputs) outputs[size_t(T::Output)] = frame.Output;
            if (rtActive && frame.CopyReflections)
            {
                outputs[size_t(T::RtReflection)] = frame.RtReflection;
                if (shared.TextureSizes[size_t(T::RtGlassReflection)])
                    outputs[size_t(T::RtGlassReflection)] = frame.RtGlassReflection;
            }
            const auto outputStart = Timing::Start();
            const bool submitted = bridge->SubmitOutputs(outputs, outputValue, true);
            if (!submitted)
            {
                static uint32_t reported = 0;
                const bool lost = IsDxvkDeviceLost();
                if (lost || Report(reported))
                    Log("Evaluate frame %llu: output copy failed, wait value %llu%s", frameId, outputValue,
                        lost ? ", DXVK device lost, retries disabled" : "");
            }
            if (Timing::exchange)
            {
                const auto end=Timing::Now();
                Log("%s game_id=%llu hz=%lld begin=%lld input_begin=%lld flush_begin=%lld flush_end=%lld input_end=%lld publish_begin=%lld publish_end=%lld posted=%lld output_begin=%lld output_end=%lld input=%llu output=%llu success=%u",
                    bridge == &dxvkBridge ? "DXVK" : "D3D9on12",frameId,Win32FrameClock::Frequency(),startCamera,inputStart,Timing::flushBegin,Timing::flushEnd,
                    inputEnd,sceneBegin,sceneEnd,posted,outputStart,end,inputValue,outputValue,unsigned(submitted));
                if (submitted) Timing::pendingPresent=frameId;
                Timing::exchange=0;
            }
            Timing::Add(TimingPart::OutputCopies, outputStart);
            rtCopySubmitted = submitted && outputs[size_t(T::RtReflection)];
            rtGlassCopySubmitted = submitted && outputs[size_t(T::RtGlassReflection)];
            if (logDxrEvaluate)
                Log("DXR first Evaluate frame %llu: submit output copies %llu ms%s", frameId, GetTickCount64() - start,
                    submitted ? "" : " (failed)");
            return submitted;
        };

        // Synchronized on the GPU: the copy of the output waits there for outputValue, and the answer is collected
        // next time
        firstDxrPending = firstEvaluation && rtActive;
        if (!bridge->WaitOnCpu())
        {
            Post(Protocol::Command::Evaluate);
            if (Timing::exchange) posted=Timing::Now();
            // Cold pipeline creation and draining the previous scene can
            // outlive a GPU wait. Collect the submission first so the render
            // thread can still recover if the helper stalls or exits.
            const bool collectFirst = firstDxrPending || sceneReset;
            if (collectFirst && !CollectPending(sceneReset)) return false;
            if (!copyOutputs()) { ScheduleRetry(); return false; }
            if (!collectFirst || lastPrepared) prepare();
            return true;
        }

        // On the CPU: the helper answers once its GPU work, which signals outputValue, has finished; it waits up to
        // CpuSyncTimeout for it. Allow extra startup time for driver pipeline creation.
        auto waitStart = Timing::Start();
        helper.Post(Protocol::Command::Evaluate);
        if (Timing::exchange) posted=Timing::Now();
        DWORD budget = firstEvaluation || sceneReset ? StartupEvaluateTimeout : CpuSyncTimeout;
        const auto answer = CollectEvaluation(budget, 0);
        bool answered = answer == HelperProcess::Answer::Ok;
        Timing::Add(TimingPart::CpuWait, waitStart);
        if (!answered)
        {
            static uint32_t reported = 0;
            bool exited = WaitForSingleObject(helper.process, 0) == WAIT_OBJECT_0;
            if (Report(reported))
                Log("Evaluate failed%s", exited ? ", the helper exited" : "");
            if (exited)
                Lost();
            else
            {
                draining = answer == HelperProcess::Answer::None;
                ScheduleRetry();
            }
            return false;
        }

        EvaluationSucceeded();
        if (!copyOutputs()) { ScheduleRetry(); return false; }
        if (lastPrepared) prepare();
        return true;
    }

    // The queued copy and the forward draw are ordered on the GPU. The shader checks the copied frame stamp.
    bool HasReflectionCopy() { return rtCopySubmitted; }

    // D3D9 can start the next frame before the helper publishes the
    // preceding screen effects. Never wait for the SDK or GPU here.
    bool PendingScreenSubmission()
    {
        if (state != State::Ready || configureFailed || dxrRetry.Suppressed() || !helper.pending ||
            pendingCommand != Protocol::Command::Evaluate || !helper.shared) return false;
        return Protocol::ScreenSubmissionPending(helper.shared->Progress);
    }

    bool HasGlassReflectionCopy()
    {
        return state == State::Ready && !configureFailed && rtGlassCopySubmitted;
    }

    // Expire only the depth and motion prepared for a possible Generate.
    // The previous pair may still wait for TakeGenerated inside a draw.
    void DiscardFramePreparation()
    {
        preparedFrameId = 0;
    }

    // The frame generation is set up and prepared with this frame's Evaluate
    bool IsFrameGenerationReady()
    {
        return state == State::Ready && !configureFailed && preparedFrameId != 0 && bridge && bridge->frameGeneration && !generationFailed;
    }

    // The last generated frame has nothing of the previous one: not worth showing
    bool WasGenerateReset()
    {
        return generatedReset;
    }

    // The frame generation's textures, and so the game's copies for them, are A8R8G8B8
    bool IsFrameGenerationEightBit()
    {
        return bridge && bridge->frameGeneration && bridge->eightBitFrames;
    }

    bool IsFrameGenerationAvailable()
    {
        return frameGenerationAvailable.load();
    }

    // Render thread, after the frame is finished: present is the frame at the output size (A16B16G16R16F, sRGB encoded
    // or scRGB, or A8R8G8B8 with IsFrameGenerationEightBit), hudLess the same before the HUD, when Evaluate was told it
    // comes. The helper generates the frame between the previous one and it, which TakeGenerated copies out later: the
    // game's GPU work goes on meanwhile. False: nothing to take.
    bool PostGenerate(IDirect3DTexture9* present, IDirect3DTexture9* hudLess, float maxLuminance, bool showReset,
        int64_t& pairStart)
    {
        pairStart = 0;
        generatedValue = 0;
        if (!IsFrameGenerationReady() || !present || !hudLess)
        {
            generationRequests = {};
            return false;
        }
        Timing::Scope timed(TimingPart::Generate);
        auto id = preparedFrameId;
        // A later Evaluate may replace the preparation before the deferred
        // image is taken. Give its original timestamp to the presentation path.
        pairStart = preparedSince;
        preparedFrameId = 0;

        if (!CollectPending() || generationFailed || !lastPrepared || configureFailed)
            return false;

        auto inputValue = ++fenceValue;
        auto outputValue = ++fenceValue;

        Inputs inputs{};
        inputs[static_cast<size_t>(Protocol::Texture::Present)] = present;
        inputs[static_cast<size_t>(Protocol::Texture::HudLess)] = hudLess;
        // A previous helper Present may still own both textures during handover.
        if (!bridge->SubmitInputs(inputs, inputValue, presentedValue))
        {
            static uint32_t reported = 0;
            if (Report(reported))
                Log("The frame for the frame generation could not be submitted");
            RetryGeneration();
            return false;
        }

        auto& shared = *helper.shared;
        shared.WaitValue = inputValue;
        shared.SignalValue = outputValue;
        SetGenerationRequest(shared,id,maxLuminance);
        shared.GenerateOutput = showReset ? Protocol::GenerationOutput::Always : Protocol::GenerationOutput::InterpolatedOnly;

        if (!bridge->WaitOnCpu())
        {
            Post(Protocol::Command::Generate);
            generatedValue = outputValue;
            return true;
        }

        auto waitStart = Timing::Start();
        helper.Post(Protocol::Command::Generate);
        const auto answer = helper.Collect(CpuSyncTimeout);
        bool answered = answer == HelperProcess::Answer::Ok;
        Timing::Add(TimingPart::CpuWait, waitStart);
        if (!answered)
        {
            static uint32_t reported = 0;
            bool exited = WaitForSingleObject(helper.process, 0) == WAIT_OBJECT_0;
            if (Report(reported))
                Log("Generate failed%s", exited ? ", the helper exited" : "");
            if (exited)
                Lost();
            else if (answer == HelperProcess::Answer::None)
            {
                draining = true;
                ScheduleRetry();
            }
            else
                RetryGeneration();
            return false;
        }
        generatedReset = shared.GenerateReset != 0;
        generatedValue = outputValue;
        return true;
    }

    enum class GeneratedResult { Skipped, Copied, Failed };

    // Render thread, any time before the next PostGenerate: the frame it posted into generated, once the helper is done
    // with it. A reset discovered after posting needs no copy or retry.
    // Only the explicit generated-frame view displays the reset output.
    GeneratedResult TakeGenerated(IDirect3DTexture9* generated, int64_t pairStart, bool afterPost)
    {
        auto value = generatedValue;
        generatedValue = 0;
        if (!value || !generated || state != State::Ready)
            return GeneratedResult::Failed;
        if (!CollectPending() || generationFailed)
            return GeneratedResult::Failed;
        // Only PostGenerate sets the output policy. An intervening Evaluate
        // can replace GenerateReset, so use the collected reset for this pair.
        // CollectPending can finish a later Evaluate. Check the original
        // pair again before flushing DXVK or acquiring a copy allocator.
        const bool expired = RenderScene::FrameExpired(pairStart,Timing::Now(),Win32FrameClock::Frequency());
        if (!Protocol::NeedsGeneratedOutput(helper.shared->GenerateOutput,generatedReset,expired))
            return GeneratedResult::Skipped;
        Textures outputs{};
        outputs[size_t(Protocol::Texture::Generated)] = generated;
        if (bridge->SubmitOutputs(outputs, value, afterPost)) return GeneratedResult::Copied;
        RetryGeneration();
        return GeneratedResult::Failed;
    }

    // The frame PostGenerate posted won't be taken
    void ResetGenerationHistory()
    {
        generationRequests = {};
        generatedValue = 0;
        generatedReset = true;
    }

    void DropGenerated()
    {
        generatedValue = 0;
    }

    // Presentation by the helper: set up, and no Present failed since
    bool IsPresentReady()
    {
        // The helper answers with its window only once Present is made
        return state == State::Ready && presentWindow && !presentFailed && !configureFailed && bridge;
    }

    // The game's textures for PostPresent are A8R8G8B8, A16B16G16R16F with HDR
    bool IsPresentEightBit()
    {
        return bridge && bridge->eightBitFrames;
    }

    // Render thread only. Poll only the submissions that reference this resource.
    bool TargetCopiesComplete(IDirect3DResource9* target)
    {
        return !bridge || !target || bridge->CopiesComplete(target);
    }

    enum class PresentResult { Posted, NeedsCopy, Failed };

    // The helper reads Present after the input fence, with HudLess only
    // when this frame also has a matching generation preparation.
    PresentResult PostPresent(IDirect3DResource9* frame, IDirect3DTexture9* hudLess, uint32_t syncInterval,
                              float maxLuminance, float delay, bool& requested)
    {
        requested = false;
        if (!IsPresentReady() || !frame)
            return PresentResult::Failed;
        const bool direct = frame->GetType() == D3DRTYPE_SURFACE;
        if (direct && (bridge != &dxvkBridge || !dxvkBridge.directPresent))
            return PresentResult::NeedsCopy;
        if (!CollectPending() || !IsPresentReady())
        {
            preparedFrameId = 0;
            return PresentResult::Failed;
        }
        const auto id = preparedFrameId;
        const bool withGeneration = hudLess && IsFrameGenerationReady() && lastPrepared;

        auto inputValue = ++fenceValue;
        auto presentValue = ++fenceValue;
        Inputs inputs{};
        inputs[static_cast<size_t>(Protocol::Texture::Present)] = frame;
        if (withGeneration)
            inputs[static_cast<size_t>(Protocol::Texture::HudLess)] = hudLess;
        // The copies wait on the GPU for the helper to have copied the frame before out of Present
        if (!bridge->SubmitInputs(inputs, inputValue, presentedValue))
        {
            // Retry only an incompatible back buffer. Preserve preparation
            // for the staged call, never retry a failed queue submission.
            if (direct && !dxvkBridge.directPresent) return PresentResult::NeedsCopy;
            preparedFrameId = 0;
            static uint32_t reported = 0;
            if (Report(reported))
                Log("The frame to present could not be submitted: the game presents");
            presentFailed = true;
            return PresentResult::Failed;
        }

        preparedFrameId = 0;
        auto& shared = *helper.shared;
        shared.WaitValue = inputValue;
        shared.SignalValue = presentValue;
        shared.SyncInterval = syncInterval;
        shared.PresentDelay = delay;
        shared.PresentGenerate = withGeneration ? 1 : 0;
        shared.GenerationAccepted = 0;
        shared.GenerateReset = 1;
        if (!withGeneration) generationRequests = {};
        if (withGeneration)
        {
            SetGenerationRequest(shared,id,maxLuminance);
            requested = !generatedReset;
        }
        Post(Protocol::Command::Present);
        presentedValue = presentValue;
        hideSent = false;
        return PresentResult::Posted;
    }

    // Render thread: the game presented this frame itself, the helper's window would hide it
    void PresentedByGame()
    {
        // PostPresent consumes its own preparation. The game may skip
        // PostGenerate entirely if a copy or HUD capture failed.
        DiscardFramePreparation();
        // Hidden by the helper, which shows it again with the next frame it presents: a hide from here lost the race with
        // the frame it still had queued, which showed the window again over the game's own frames (switched to exclusive
        // fullscreen, the picture froze)
        if (!presentWindow || hideSent || state != State::Ready || !CollectPending())
            return;
        generationRequests = {};
        Post(Protocol::Command::Hide);
        hideSent = true;
    }

    // UpscalerTimingLog
    bool HasCameraPresent() { return Timing::pendingPresent!=0; }

    void MarkCameraReady(bool external)
    {
        if (!Timing::pendingPresent) return;
        Log("D3D9 ready_id=%llu before_present=%lld external=%u",Timing::pendingPresent,Timing::Now(),unsigned(external));
        if (external) Timing::pendingPresent=0;
    }

    uint64_t TakeCameraPresent()
    {
        const auto id=Timing::pendingPresent;
        Timing::pendingPresent=0;
        return id;
    }

    void EndCameraPresent(uint64_t id,int64_t start)
    {
        Log("D3D9 present_id=%llu present_begin=%lld present_end=%lld",id,start,Timing::Now());
    }

    void SetTimingLog(bool enabled,bool rays=false)
    {
        Timing::profileCamera=rays;
        if (enabled && !Timing::enabled)
        {
            Timing::Reset();
            Timing::lastFrame = 0;
        }
        Timing::enabled = enabled;
    }

    // The frame generation's parts of the timing: a start, 0 while it is off, then the part it was
    int64_t TimingStart()
    {
        return Timing::Start();
    }

    void TimingAdd(TimingPart part, int64_t start)
    {
        Timing::Add(part, start);
    }

    // The job object ends the helper with the game, and the helper also watches the game process
    void Shutdown()
    {
        helper.Stop(false);
    }
}
