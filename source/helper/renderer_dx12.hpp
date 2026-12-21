#pragma once

#include <array>
#include <future>
#include <memory>
#include <cwchar>
#include <dxgi.h>
#include "dxrscene.hpp"
#include "dxrreflections.hpp"
#include "renderer_upscaler.hpp"

namespace RenderScene::DX12
{
    inline bool IsRadv(const DXGI_ADAPTER_DESC1& desc)
    {
        return std::wcsstr(desc.Description, L"RADV") != nullptr;
    }

    template<UINT Slots> using AsyncFog = DxrReflections::AsyncFog<Slots>;

    // Read-only host guides for the current frame.
    struct ScreenInputs
    {
        ID3D12Resource *color{}, *depth{}, *normal{}, *specular{}, *ssr{};
        ID3D12Resource *glassColor{}, *diffuse{}, *material{}, *water{};
        ID3D12Resource *environment{}, *motion{}, *reactive{};
        const float* environmentView{};
        // Optional vertical finish on untagged surfaces. Minimum gloss,
        // specular mask start, reciprocal mask width and peak gloss.
        std::array<float,4> verticalFinish{};
        // Camera-only or incomplete motion still supports filtering.
        // It cannot establish that the receiver is stationary.
        bool partialMotion{};
    };

    struct Targets
    {
        UINT width{}, height{};
        ID3D12Resource *hdr{}, *reflection{};
        // RGB is prelit linear radiance weighted by sheet reflectance.
        // Add after local lighting. Alpha carries the pane depth.
        ID3D12Resource *glass{};
        bool exportReflectionMotion = true;
        // Set only when glass still contains the last rendered result.
        // A rotating or cleared target needs a full refresh.
        bool glassHistoryAvailable = false;
    };

    struct Result
    {
        ID3D12Resource *color{}, *reflectionMotion{};
        bool glassWritten{}, reflectionWritten{}, pending{}, failed{};
    };

    // One instance per device and direct queue. The host owns submission,
    // frame fences and presentation. The packet must outlive the frame.
    template<UINT Slots>
    class Renderer
    {
        using Log = DxrReflections::LogFunction;
        // One release slot per renderer, even across a rapid RT off/on
        // toggle. Its async future joins at renderer destruction.
        std::future<void> releaseJob;
        std::unique_ptr<DxrScene::Scene> scene;
        DxrReflections::Pass<Slots> pass;
        Upscaler upscaler;
        ID3D12Device* adapter = nullptr;
        ID3D12CommandQueue* direct = nullptr;
        bool allowStableTop = true;

    public:
        void SetAdapter(UINT vendor, UINT id, bool radv, const wchar_t* cacheFolder = nullptr, TraceStartup* startup = nullptr)
        {
            allowStableTop = DxrScene::TopPlan::SupportsStableTop(vendor,id,radv);
            pass.SetAdapter(vendor,id,radv,cacheFolder,startup);
        }
        bool Ready() const { return Frame() && scene->HasTop(); }
        bool HasStorefronts() const { return Ready() && scene->HasStorefronts(); }
        const FrameData* Frame() const { return scene ? scene->Frame() : nullptr; }
        void InvalidateHistory() { pass.InvalidateHistory(); }
        void TrimTargets(UINT width, UINT height, bool reflections) { pass.TrimTargets(width, height, reflections); }
        // Drain in-flight work first. RT-only changes keep temporal SDK
        // contexts alive, including a frame prepared for presentation.
        void ReleaseRayTracingPasses() { pass.Release(); }
        void ReleasePasses() { upscaler.ReleaseContexts(); ReleaseRayTracingPasses(); }

        Upscaler& GetUpscaler() { return upscaler; }
        const Upscaler& GetUpscaler() const { return upscaler; }
        ID3D12Fence* SceneFence() const { return scene ? scene->Fence() : nullptr; }
        uint64_t SceneSubmittedFence() const { return scene ? scene->SubmittedFence() : 0; }

        // Call after draining in-flight work, before unmapping the packet.
        void ReleaseRayTracing(Log log = nullptr, uint64_t headroom = 0)
        {
            ReleaseRayTracingPasses();
            const bool report = scene && log;
            const auto start = GetTickCount64();
            const bool deferred = report && scene->RetireAfterDrain(log,headroom);
            scene.reset();
            if (report) log("DXR scene shutdown %llu ms (deferred %u)", GetTickCount64()-start, unsigned(deferred));
            direct = nullptr;
            adapter = nullptr;
        }

        // Full teardown before replacing the device or unloading the host.
        void Release(Log log = nullptr, uint64_t headroom = 0)
        {
            upscaler.Shutdown();
            ReleaseRayTracing(log, headroom);
        }

        bool Update(Packet& packet, ID3D12Device* device, ID3D12CommandQueue* queue, Log log, bool warmingUp = false,
            ID3D12Fence* waitBefore = nullptr, uint64_t waitBeforeValue = 0, uint64_t resetHeadroom = 0)
        {
            const bool validHost = device && queue && log && (!direct || (direct == queue && adapter == device));
            if (!validHost || packet.Signature != Magic)
            {
                if (scene) scene->DetachFrame();
                InvalidateHistory();
                return validHost; // No published frame is a transient condition.
            }
            if (!scene)
            {
                scene = std::make_unique<DxrScene::Scene>(allowStableTop,&releaseJob);
                if (!allowStableTop) log("DXR scene: using exact TLAS counts and motion-only refits on this adapter");
            }
            adapter = device;
            direct = queue;
            scene->Update(packet,device,queue,log,warmingUp,waitBefore,waitBeforeValue,resetHeadroom);
            return !scene->Unavailable();
        }

        Result Render(ID3D12GraphicsCommandList*& cmd, UINT slot, const Targets& targets, Log log,
                      const ScreenInputs& s, AsyncFog<Slots>* fog = nullptr)
        {
            Result result;
            if (!Ready()) return result;
            auto* output = targets.reflection;
            const bool needsOutput = (Frame()->Flags & ReflectionFlags::Reflections) || targets.glass;
            if (!cmd || (needsOutput && !output) || !log || slot>=Slots || !targets.width || !targets.height ||
                !s.color || !s.depth || !s.normal || !s.specular ||
                (s.environment && !s.environmentView))
            {
                result.failed = true;
                return result;
            }
            result.glassWritten = pass.Execute(cmd,fog,direct,slot,*scene,
                s.color,s.depth,s.normal,s.specular,s.ssr,output,targets.glass,s.glassColor,
                s.diffuse,s.material,s.water,s.environment,s.environmentView,s.motion,s.reactive,
                targets.width,targets.height,targets.hdr,result.color,log,s.verticalFinish,targets.exportReflectionMotion,
                targets.glassHistoryAvailable,s.partialMotion);
            result.failed = pass.Failed();
            result.pending = pass.PipelinesPending();
            result.reflectionWritten = pass.ReflectionWritten();
            if (pass.MotionReady()) result.reflectionMotion = pass.MotionTexture();
            return result;
        }

        void MarkFailed() { if (scene) scene->MarkFailed(); }
    };
}
