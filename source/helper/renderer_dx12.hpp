#pragma once

#include <future>
#include <memory>
#include <cwchar>
#include <dxgi.h>
#include "renderer_screen.hpp"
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
        void DiscardRecording(UINT slot) { pass.DiscardRecording(slot); }
        void TrimTargets(UINT width, UINT height, bool reflections) { pass.TrimTargets(width, height, reflections); }
        // Drain in-flight work first. RT-only changes keep temporal SDK
        // contexts alive, including a frame prepared for presentation.
        void ReleaseRayTracingPasses() { pass.Release(); }
        void ReleasePasses() { upscaler.ReleaseContexts(); ReleaseRayTracingPasses(); }

        Upscaler& GetUpscaler() { return upscaler; }
        const Upscaler& GetUpscaler() const { return upscaler; }
        ID3D12Fence* SceneFence() const { return scene ? scene->Fence() : nullptr; }
        bool NeedsReleaseBudget(bool motionOnly = false) const { return scene && scene->NeedsReleaseBudget(motionOnly); }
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
            ID3D12Fence* waitBefore = nullptr, uint64_t waitBeforeValue = 0, uint64_t releaseHeadroom = 0)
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
            scene->Update(packet,device,queue,log,warmingUp,waitBefore,waitBeforeValue,releaseHeadroom);
            return !scene->Unavailable();
        }

        // Hosts that may discard the list can request deferred confirmation.
        // Publish it after submission while the same packet is still mapped.
        Result Render(ID3D12GraphicsCommandList*& cmd, UINT slot, Targets targets, Log log,
                      const ScreenInputs& s, AsyncFog<Slots>* fog = nullptr, ScreenSubmission* pending = nullptr)
        {
            if (pending) *pending = {};
            Result result;
            if (!Ready()) return result;
            const bool reflections = (Frame()->Flags & ReflectionFlags::Reflections) != 0;
            const auto reject = [&]()
            {
                InvalidateHistory();
                result.failed = true;
                return result;
            };
            if (!cmd || !log || slot >= Slots || !targets.Compatible(s,reflections)) return reject();

            // An unused placeholder must never be queried or bound as a UAV.
            if (!reflections) targets.reflection = nullptr;
            const auto fits = [&](ID3D12Resource* resource, const D3D12_RESOURCE_DESC& desc)
            {
                return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                    desc.DepthOrArraySize == 1 && desc.SampleDesc.Count == 1 &&
                    (resource == s.normal || (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) &&
                    targets.Fits(desc.Width,desc.Height,resource == targets.glass);
            };
            auto* extent = reflections ? targets.reflection : s.normal;
            const auto capacity = extent->GetDesc();
            if (!fits(extent,capacity) || (targets.hdr && !fits(targets.hdr,targets.hdr->GetDesc())) ||
                (targets.glass && !fits(targets.glass,targets.glass->GetDesc()))) return reject();

            result.glassWritten = pass.Execute(cmd,fog,direct,slot,*scene,s,targets,capacity,result.color,log,pending);
            result.failed = pass.Failed();
            result.pending = pass.PipelinesPending();
            result.reflectionWritten = pass.ReflectionWritten();
            if (pass.MotionReady()) result.reflectionMotion = pass.MotionTexture();
            return result;
        }

        void MarkFailed() { if (scene) scene->MarkFailed(); }
    };
}
