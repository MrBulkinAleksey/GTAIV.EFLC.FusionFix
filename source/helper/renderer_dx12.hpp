#pragma once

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

    using RasterTimings = DxrReflections::RasterTimings;
    template<UINT Slots> using AsyncFog = DxrReflections::AsyncFog<Slots>;

    // Optional guides for integrations which augment an existing rasterizer.
    struct ScreenInputs
    {
        ID3D12Resource *color{}, *depth{}, *normal{}, *specular{}, *ssr{};
        ID3D12Resource *glassColor{}, *diffuse{}, *material{}, *water{};
        ID3D12Resource *environment{}, *motion{}, *reactive{};
        const float* environmentView{};
    };

    struct Targets
    {
        UINT width{}, height{};
        // A camera can write directly to a caller-owned HDR UAV. Integrations
        // with a separate reflection UAV may request internal HDR storage.
        ID3D12Resource *hdr{}, *reflection{}, *glass{}, *hudOverlay{};
        // Optional matching camera inputs in NON_PIXEL_SHADER_RESOURCE state.
        // HDR background, standard device Z and premultiplied diffuse decals.
        ID3D12Resource *background{}, *layerDepth{}, *decalLayer{};
        // Optional resolved gloss (G), packed primary cutouts and UV motion.
        ID3D12Resource *decalGloss{}, *coverageLayer{}, *layerMotion{}, *effectLayer{};
        // Optional square HDR hemisphere. Alpha -1 marks sky. The eight floats
        // describe origin, age + 1 and the two horizontal projection axes.
        ID3D12Resource* environment{};
        const float* environmentView{};
    };

    struct Result
    {
        ID3D12Resource *color{}, *depth{}, *motion{}, *reflectionMotion{};
        ID3D12Resource *diffuseAlbedo{}, *specularAlbedo{}, *normalRoughness{};
        // Reserved for ray reconstruction. The current camera exports no hit-distance guide.
        ID3D12Resource* specularHitDistance{};
        uint32_t view{};
        bool glassWritten{}, reflectionWritten{}, pending{}, failed{};
    };

    // One instance per device and direct queue. The host owns submission,
    // frame fences and presentation. The packet must outlive the frame.
    template<UINT Slots>
    class Renderer
    {
        using Log = DxrReflections::LogFunction;
        std::unique_ptr<DxrScene::Scene> scene;
        DxrReflections::Pass<Slots> pass;
        Upscaler upscaler;
        ID3D12Device* adapter = nullptr;
        ID3D12CommandQueue* direct = nullptr;
        bool independent = false;
        bool allowStableTop = true;
        bool measureCompact = false;

    public:
        void SetAdapter(UINT vendor, UINT id, bool radv, const wchar_t* cacheFolder = nullptr)
        {
            allowStableTop = DxrScene::TopPlan::SupportsStableTop(vendor,id,radv);
            pass.SetAdapter(vendor,id,radv,cacheFolder);
        }
        void SetExportGuides(bool enable) { pass.SetExportGuides(enable); }
        template<class Visit>
        bool VisitReconstruction(Visit visit) const { return pass.VisitReconstruction(visit); }
        void SetPathPolicy(CameraPathPolicy policy) { pass.SetPathPolicy(policy); }
        void SetSamplingDomains(UINT domains) { pass.SetSamplingDomains(domains); }
        void SetCameraDiagnostic(UINT channel) { pass.SetCameraDiagnostic(channel); }
        ID3D12Resource* CameraDiagnostic() const { return pass.CameraDiagnostic(); }
        const RasterTimings& LastRasterTimings() const { return pass.LastRasterTimings(); }
        void EnableOfflineSizeQueries(bool enable) { measureCompact = enable; }
        void WriteBlasStats(std::FILE* out) { if (scene && out) scene->WriteBlasStats(out); }
        void SetDetailScale(float scale) { if (scene) scene->SetDetailScale(scale); }
        DxrScene::Scene::GeometryStats GeometryTimings() const
        {
            return scene ? scene->GeometryTimings() : DxrScene::Scene::GeometryStats{};
        }
        void InspectGeometry(std::FILE* out) const { if (scene && out) scene->InspectGeometry(out); }
        bool Ready() const { return Frame() && scene->HasTop(); }
        bool HasStorefronts() const { return Ready() && scene->HasStorefronts(); }
        const FrameData* Frame() const { return scene ? scene->Frame() : nullptr; }
        bool IndependentCameraRequested() const
        {
            const auto* f = Frame();
            return f && IndependentCamera(f->Fx.Debug,scene->RasterDisabled());
        }
        void InvalidateHistory() { pass.InvalidateHistory(); }
        void ReleasePasses() { upscaler.ReleaseContexts(); pass.Release(); }

        Upscaler& GetUpscaler() { return upscaler; }
        const Upscaler& GetUpscaler() const { return upscaler; }
        ID3D12Fence* SceneFence() const { return scene ? scene->Fence() : nullptr; }
        uint64_t SceneSubmittedFence() const { return scene ? scene->SubmittedFence() : 0; }

        // Call after draining in-flight work, before unmapping the packet.
        void Release()
        {
            upscaler.Shutdown();
            ReleasePasses();
            scene.reset();
            direct = nullptr;
            adapter = nullptr;
        }

        bool Update(Packet& packet, ID3D12Device* device, ID3D12CommandQueue* queue, Log log, bool warmingUp = false,
            ID3D12Fence* waitBefore = nullptr, uint64_t waitBeforeValue = 0)
        {
            if (!device || !queue || !log || (direct && (direct!=queue || adapter!=device))) return false;
            if (packet.Signature != Magic) return true; // producer has not published yet
            if (!scene)
            {
                scene = std::make_unique<DxrScene::Scene>(allowStableTop);
                scene->EnableOfflineSizeQueries(measureCompact);
                if (!allowStableTop) log("DXR scene: using exact TLAS counts and motion-only refits on this adapter");
            }
            adapter = device;
            direct = queue;
            scene->Update(packet,device,queue,log,warmingUp,waitBefore,waitBeforeValue);
            return !scene->Unavailable();
        }

        Result Render(ID3D12GraphicsCommandList*& cmd, UINT slot, const Targets& targets, Log log,
                      const ScreenInputs* screen = nullptr, AsyncFog<Slots>* fog = nullptr)
        {
            Result result;
            if (!Ready()) return result;
            auto* output = targets.reflection ? targets.reflection : targets.hdr;
            if (!cmd || !output || !log || slot>=Slots || !targets.width || !targets.height ||
                (screen && (!targets.reflection || !screen->color || !screen->depth || !screen->normal ||
                            !screen->specular || (screen->environment && !screen->environmentView))))
            {
                result.failed = true;
                return result;
            }
            if (!screen)
            {
                const auto* frame = Frame();
                auto valid = [&](ID3D12Resource* resource)
                {
                    const auto d = resource->GetDesc();
                    return d.Width>=targets.width && d.Height>=targets.height &&
                        d.Format==DXGI_FORMAT_R16G16B16A16_FLOAT && d.Dimension==D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                        d.DepthOrArraySize==1 && d.SampleDesc.Count==1 && (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
                };
                auto layer = [&](ID3D12Resource* resource, DXGI_FORMAT format)
                {
                    if (!resource) return true;
                    const auto d = resource->GetDesc();
                    return d.Width>=targets.width && d.Height>=targets.height && d.Format==format &&
                        d.Dimension==D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.DepthOrArraySize==1 && d.SampleDesc.Count==1 &&
                        !(d.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) && resource!=output && resource!=targets.hdr;
                };
                if (targets.environment)
                {
                    const auto d = targets.environment->GetDesc();
                    if (!targets.environmentView || d.Width != d.Height || d.Width < 2 ||
                        d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.DepthOrArraySize != 1 ||
                        d.Format != DXGI_FORMAT_R16G16B16A16_FLOAT || d.SampleDesc.Count != 1 ||
                        (d.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) ||
                        targets.environment == output || targets.environment == targets.hdr)
                    {
                        result.failed = true;
                        return result;
                    }
                }
                if ((targets.layerDepth && (!layer(targets.layerDepth,DXGI_FORMAT_R32_FLOAT) ||
                        !layer(targets.background,DXGI_FORMAT_R16G16B16A16_FLOAT) ||
                        !layer(targets.decalLayer,DXGI_FORMAT_B8G8R8A8_UNORM) ||
                        !layer(targets.effectLayer,DXGI_FORMAT_R16G16B16A16_FLOAT) ||
                        !layer(targets.decalGloss,DXGI_FORMAT_B8G8R8A8_UNORM) ||
                        !layer(targets.coverageLayer,DXGI_FORMAT_B8G8R8A8_UNORM) ||
                        !layer(targets.layerMotion,DXGI_FORMAT_R16G16_FLOAT))) ||
                    !frame || !CameraView(frame->Fx.Debug) ||
                    (!(frame->SceneEpoch & RasterEpoch) && !IndependentCameraRequested()) ||
                    !valid(output) || (targets.hdr && targets.hdr!=output && !valid(targets.hdr)))
                {
                    result.failed = true;
                    return result;
                }
            }
            pass.SetHudOverlay(targets.hudOverlay);
            const bool cameraOnly = screen == nullptr;
            if (independent != cameraOnly)
            {
                independent = cameraOnly;
                pass.InvalidateHistory();
            }
            const ScreenInputs empty{};
            const auto& s = screen ? *screen : empty;
            result.glassWritten = pass.Execute(cmd,fog,direct,slot,*scene,
                cameraOnly && targets.layerDepth ? targets.background : s.color,cameraOnly ? targets.layerDepth : s.depth,
                cameraOnly && targets.layerDepth ? targets.coverageLayer : s.normal,
                cameraOnly && targets.layerDepth ? targets.decalGloss : s.specular,s.ssr,output,targets.glass,
                cameraOnly && targets.layerDepth ? targets.effectLayer : s.glassColor,
                cameraOnly && targets.layerDepth ? targets.decalLayer : s.diffuse,s.material,s.water,
                cameraOnly ? targets.environment : s.environment,cameraOnly ? targets.environmentView : s.environmentView,
                cameraOnly && targets.layerDepth ? targets.layerMotion : s.motion,s.reactive,
                targets.width,targets.height,targets.hdr,result.color,log,independent);
            // Optional camera failures leave a live host's original colour intact.
            result.failed = pass.Failed() || (independent && !targets.reflection && pass.CameraFailed());
            result.pending = pass.PipelinesPending();
            result.reflectionWritten = pass.ReflectionWritten();
            if (pass.MotionReady()) result.reflectionMotion = pass.MotionTexture();
            result.view = pass.ActiveSceneView();
            if (result.view>=RasterView)
            {
                result.depth = pass.RasterDepth();
                result.motion = pass.RasterMotion();
                result.diffuseAlbedo = pass.RasterDiffuseAlbedo();
                result.specularAlbedo = pass.RasterSpecularAlbedo();
                result.normalRoughness = pass.RasterNormalRoughness();
            }
            return result;
        }

        void ConfirmSubmission(const Result& result)
        {
            if (!result.color || result.failed || !pass.CanReduceRaster()) return;
            if (result.view==ReducedRasterView ||
                (independent && !result.pending && IndependentCameraRequested() && result.view==Frame()->Fx.Debug))
                scene->ConfirmReducedRaster();
        }
        void MarkFailed() { if (scene) scene->MarkFailed(); }

        // Upscale a rendered DX12 frame directly using this renderer's own color,
        // depth and motion buffers (FSR or DLSS via RenderScene::DX12::Upscaler).
        bool UpscaleResult(ID3D12GraphicsCommandList* cmd, const Result& rendered, ID3D12Resource* output,
                           uint32_t renderW, uint32_t renderH, uint32_t displayW, uint32_t displayH,
                           float frameTimeMs, float sharpness, float fovY, bool reset, Log log)
        {
            const auto* f = Frame();
            if (!cmd || !f || !rendered.color || !rendered.depth || !rendered.motion || !output) return false;
            UpscaleInputs in{};
            in.color = rendered.color;
            in.depth = rendered.depth;
            in.motion = rendered.motion;
            in.diffuseAlbedo = rendered.diffuseAlbedo;
            in.specularAlbedo = rendered.specularAlbedo;
            in.normalRoughness = rendered.normalRoughness;
            in.specularHitDistance = rendered.specularHitDistance;
            in.output = output;
            in.renderWidth = renderW;
            in.renderHeight = renderH;
            in.displayWidth = displayW;
            in.displayHeight = displayH;
            in.jitterX = f->Jitter[0];
            in.jitterY = f->Jitter[1];
            in.motionScaleX = float(renderW);
            in.motionScaleY = float(renderH);
            in.sharpness = sharpness;
            in.frameTimeMs = frameTimeMs;
            in.cameraNear = f->NearClip;
            in.cameraFar = f->FarClip;
            in.cameraFovY = fovY;
            in.reset = reset;
            return upscaler.Upscale(cmd, in, log);
        }
        static void TransitionLighting(ID3D12GraphicsCommandList* cmd, ID3D12Resource* resource, bool read)
        {
            DxrReflections::Pass<Slots>::TransitionLighting(cmd,resource,read);
        }
    };
}
