module;

#include <common.hxx>
#include <d3dx9tex.h>
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <random>
#include <regex>
#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <vector>
#include <unordered_map>
#include "FusionLog.hpp"
#include "exterior_hemisphere.hpp"
#include "helper/reflectionstamp.hlsli"
#include "raytracing_scene_protocol.hpp"

export module ssr;

import common;
import comvars;
import d3dx9_43;
import framegeneration;
import framehistory;
import hdr;
import natives;
import settings;
import shaders;
import renderscale;
import renderskip;
import temporal;
import upscaler;
import postfxprofiler;
import postfxresources;
import screenquad;
import ssrtrace;
import postfxpass;

#ifndef SAFE_RELEASE
#define SAFE_RELEASE(p) { if (p) { (p)->Release(); (p)=NULL; } }
#endif

using RageDirect3DDevice9::RealDevice;
using RageDirect3DDevice9::SetTextureBoth;
using RageDirect3DDevice9::SetSamplerStateBoth;
using namespace PostFxProfiler;
using namespace PostFxPass;

export bool WantsRayEnvironment()
{
    auto& R = PostFxResources;
    const auto& h = R.SSREffectHandles;
    const auto frame = FrameHistory::Frame();
    return frame && R.environmentFrame != frame && R.bRTEnvironment && !R.bInteriorScene && R.RTReflectionsEnabled() &&
        Upscaler::IsAvailable(Upscaler::Backend::Native) && R.RTEnvironmentSurf && R.SSREffect &&
        h.techEnvironment && h.EnvironmentDepthTex2D && h.EnvironmentColorTex2D && h.fEnvironmentDepthSide;
}

// Copy the native exterior map before the engine releases its INTZ attachment.
// The matrix in c12..15 is gViewInverse of the paraboloid draw (gta_default VS9).
export void CaptureRayEnvironment(IDirect3DTexture9* color, const GtaIV::ExteriorHemisphere* geometryView)
{
    if (!color || !WantsRayEnvironment()) return;
    auto& R = PostFxResources;
    auto* effect = R.SSREffect;
    const auto& h = R.SSREffectHandles;
    R.environmentFrame = 0;
    auto* device = rage::grcDevice::GetD3DDevice();
    if (!device) return;
    auto* real = RealDevice(device);
    if (!real) return;
    GtaIV::ExteriorHemisphere hemisphere;
    if (geometryView) hemisphere = *geometryView;
    else
    {
        float view[4][4];
        if (FAILED(real->GetVertexShaderConstantF(12, view[0], 4)) || !hemisphere.Read(view)) return;
    }

    IDirect3DSurface9 *target = nullptr, *level = nullptr, *depth = nullptr;
    IDirect3DTexture9* radial = nullptr;
    D3DSURFACE_DESC d{}, c{};
    const bool ready = SUCCEEDED(real->GetRenderTarget(0, &target)) && target &&
        SUCCEEDED(color->GetSurfaceLevel(0, &level)) && target == level &&
        SUCCEEDED(target->GetDesc(&c)) && c.Width == c.Height && c.Width >= Upscaler::EnvironmentSide &&
        SUCCEEDED(real->GetDepthStencilSurface(&depth)) && depth && SUCCEEDED(depth->GetDesc(&d)) &&
        d.Width == c.Width && d.Height == c.Height && d.Format == D3DFORMAT(MAKEFOURCC('I','N','T','Z')) &&
        SUCCEEDED(depth->GetContainer(__uuidof(IDirect3DTexture9), reinterpret_cast<void**>(&radial))) && radial;
    SAFE_RELEASE(target);
    SAFE_RELEASE(level);
    SAFE_RELEASE(depth);
    if (!ready)
    {
        SSRTrace::Line("environment: no matching colour and INTZ pair, colour %ux%u depth %ux%u format %u",
            c.Width, c.Height, d.Width, d.Height, unsigned(d.Format));
        return;
    }

    ScreenSpacePass state(device, kSSRRenderStates);
    constexpr float side = float(Upscaler::EnvironmentSide);
    const float depthSide = GtaIV::ExteriorHemisphere::DepthFootprintSide(c.Width, Upscaler::EnvironmentSide);
    const bool haveTable = R.SkyViewTex && R.rayTableFrame && R.nSkyViewFrame &&
        FrameHistory::Frame()-R.rayTableFrame <= 1u && FrameHistory::Frame()-R.nSkyViewFrame <= 2u &&
        R.CloudLastSkyUnits > 0.f && R.CloudLastPbrShare > 0.f;
    D3DXVECTOR4 table(R.rayTableSun[0],R.rayTableSun[1],R.CloudLastSkyUnits,0.f);
    if (haveTable && SUCCEEDED(effect->SetTexture("RayTableTex2D",R.SkyViewTex->mD3DTexture)) &&
        SUCCEEDED(effect->SetFloatArray("RayTableClamp",R.rayTableClamp,3)))
        table.w = R.CloudLastPbrShare;
    effect->SetVector("RayTableParams",&table);
    const bool ok = state && SUCCEEDED(effect->SetFloat(h.fEnvironmentDepthSide, depthSide)) &&
        SUCCEEDED(effect->SetTexture(h.EnvironmentColorTex2D, color)) &&
        SUCCEEDED(effect->SetTexture(h.EnvironmentDepthTex2D, radial)) &&
        DrawEffectPass(device, effect, h.techEnvironment, R.RTEnvironmentSurf, side, side);
    effect->SetTexture("RayTableTex2D",nullptr);
    effect->SetTexture(h.EnvironmentColorTex2D, nullptr);
    effect->SetTexture(h.EnvironmentDepthTex2D, nullptr);
    radial->Release();
    if (!ok) return;
    std::memcpy(R.environmentView, hemisphere.origin, sizeof(hemisphere.origin));
    std::memcpy(R.environmentView + 4, hemisphere.basis, sizeof(hemisphere.basis));
    R.environmentFrame = FrameHistory::Frame();
    SSRTrace::Line("environment: frame %u, %ux%u INTZ, centre %.2f %.2f %.2f", R.environmentFrame,
        c.Width, c.Height, R.environmentView[0], R.environmentView[1], R.environmentView[2]);
}

using Layout = PostFxResource::ReflectionLayout;

// Screen space reflections (SSR.fx) before deferred lighting, and the debug view over the frame.

export void RenderScreenSpaceReflections()
{
    auto& R = PostFxResources;
    R.bSSRHistoryThisFrame = false;
    R.bWaterDoneThisFrame = false;
    R.waterGuideFrame = 0;
    R.SSRResult = nullptr;
    R.bSSRReprojValid = false;
    R.bSSRValidThisFrame = false;
    R.bSSRDebugValid = false;
    auto& work = R.reflectionWork;
    auto& targets = work.targets;
    work.guideFrame = 0;
    R.bGlassFrameValid = false;
    R.vehicleGlassRequestFrame = 0;
    const bool enabled = R.SSREnabled() && R.fSSRIntensity > 0.0f;
    // Keep the masks across cuts and dry views. Only an explicit switch
    // off retires them, after the last helper read of the guide.
    const bool dropMasks = R.WaterMaskTex[0] && !R.WaterSSREnabled();
    if ((R.WaterGuide || dropMasks) && !R.RTWaterFlags() &&
        Upscaler::TargetCopiesComplete(R.WaterGuide))
    {
        if (dropMasks) R.ReleaseWaterMask();
        else R.ReleaseWaterGuide();
    }
    if ((!enabled || !R.bGlassReflections) && (R.vehicleGlass.width || R.vehicleGlass.failedAt))
        R.ReleaseVehicleGlass();
    if (!enabled && work.layout.size[Layout::Trace].width)
        PrepareScreenTargets<Layout>(nullptr, work, {});

    if (!R.SSRSurf)
    {
        SSRTrace::Line("ssr: left, no SSRSurf");
        return;
    }

    IDirect3DDevice9* pDevice = rage::grcDevice::GetD3DDevice();
    if (!pDevice)
        return;

    auto discard = [&]()
    {
        work.historyFrame = 0;
        work.guideFrame = 0;
        R.vehicleGlassRequestFrame = 0;
        R.bSSRReprojValid = false;
        R.SSRResult = R.TransparentTex();
        if (!R.SSRResult && R.SSRTex && SUCCEEDED(pDevice->ColorFill(R.SSRSurf, nullptr, 0)))
            R.SSRResult = R.SSRTex->mD3DTexture;
    };

    const bool rayAvailable = R.RTReflectionsEnabled() && R.bRTReflectionValid && R.RayWorldTexture() &&
        R.rayWorld.width == R.sceneWidth && R.rayWorld.height == R.sceneHeight && FrameHistory::CanReproject(R.nRTReflectionFrame);
    const bool helperTrace = enabled && rayAvailable && R.HelperScreenEffect(R.ScreenReflection);
    if (helperTrace && work.layout.size[Layout::Trace].width && work.handoff.Observe(FrameHistory::Frame()))
    {
        // Keep the full-size resolve and pre-fog scene for DXR and water.
        // A pending guide copy defers retirement until a later frame.
        PrepareScreenTargets<Layout>(nullptr, work, {});
        R.ReleaseVehicleGlass();
    }
    bool ssrOn = enabled && !helperTrace && FrameHistory::CanReproject(R.nSSRHistoryFrame);
    if (!ssrOn && !rayAvailable)
    {
        discard();
        return;
    }

    rage::grcViewport* vp = rage::GetCurrentViewport();
    if (vp && SSRTrace::Active())
        SSRTrace::Line("ssr: vp %p %dx%d near %.3f far %.1f", static_cast<void*>(vp), int(vp->mWidth), int(vp->mHeight), vp->mNearClip, vp->mFarClip);
    auto* depth = LightingDepth();
    D3DSURFACE_DESC scene{};
    if (!R.SSREffect || !R.SSREffectHandles.techSSR || !depth || !vp || R.fSSRIntensity <= 0.0f ||
        !R.SSRTex || !R.SSRTex->mD3DTexture || FAILED(R.SSRSurf->GetDesc(&scene)) ||
        scene.Width != RenderScale::ToRenderWidth(uint32_t(vp->mWidth)) ||
        scene.Height != RenderScale::ToRenderHeight(uint32_t(vp->mHeight)))
    {
        SSRTrace::Line("ssr: missing effect, depth or matching scene target, intensity %.2f", R.fSSRIntensity);
        discard();
        return;
    }

    const float width = float(scene.Width), height = float(scene.Height);
    const bool wantHistory = R.fSSRTemporalBlend > 0.0f && R.SSREffectHandles.techSSRTemporal;
    const bool wantNeighbours = R.fSSRNeighbourFill > 0.0f;
    const bool wantFill = wantNeighbours || R.fSSRFallback > 0.0f;
    if (ssrOn)
    {
        if (!R.scalarDistance.has_value()) R.scalarDistance = SupportsScalarMrt(pDevice, false);
        const auto plan = Layout::Plan(scene.Width, scene.Height, {
            .half = R.SSRHalfRes(), .guide = R.RTReflectionsEnabled(), .halfDepth = !R.SSRMarchFullDepth(),
            .smoothing = R.fSSRDenoiseRadius > 0.0f, .glass = R.bGlassReflections, .fallback = R.fSSRFallback > 0.0f,
            .neighbours = wantNeighbours, .distanceGate = R.fSSRNeighbourFillMinDistance > 0.0f,
            .temporal = wantHistory, .scalarDistance = *R.scalarDistance
        });
        ssrOn = R.SSRHistoryTex && R.SSRHistoryTex->mD3DTexture && PrepareScreenTargets<Layout>(pDevice, work, plan);
        if (!ssrOn && !rayAvailable)
        {
            discard();
            return;
        }
    }

    const bool half = ssrOn && work.layout.Half();
    const float passWidth = half ? float(work.layout.size[Layout::Trace].width) : width;
    const float passHeight = half ? float(work.layout.size[Layout::Trace].height) : height;
    auto* ssrSurf = half ? targets[Layout::HalfResolve].surface : R.SSRSurf;
    auto* ssrTex = half ? targets[Layout::HalfResolve].texture : R.SSRTex->mD3DTexture;
    // Glass is consumed by the trace. The fill then propagates through
    // this same target and is consumed by the resolve before denoising.
    auto* filterSurface = targets[Layout::Filter].surface;
    auto* filterTexture = targets[Layout::Filter].texture;

    ScreenSpacePass state(pDevice, kSSRRenderStates);
    if (!state || !SetTextureBoth(pDevice, 3, nullptr))
    {
        discard();
        return;
    }

    auto& h = R.SSREffectHandles;
    ID3DXEffect* effect = R.SSREffect;
    D3DMATRIX proj = *(D3DMATRIX*)vp->mProjectionMatrix;

    ScreenQuad screenQuad = {};
    // SetRenderTarget selects the full viewport for each draw. Keep the
    // quad and the reconstruction basis on the same grid.
    auto setPassSize = [&](float w, float hgt)
    {
        screenQuad = ScreenQuad::Full(w, hgt);
        return SetTargetSize(effect, h, proj, w, hgt);
    };
    if (!setPassSize(passWidth, passHeight) || !SetDepthRange(effect, h, vp->mNearClip, vp->mFarClip) ||
        FAILED(effect->SetTexture(h.DepthTex2D, depth)) ||
        FAILED(effect->SetTexture(h.HistoryTex2D, ssrOn ? R.SSRHistoryTex->mD3DTexture : nullptr)))
    {
        discard();
        return;
    }
    // The effect retains its last successful bindings. Enable the ray
    // path only with a matching texture, grid and frame stamp. A local
    // trace can still run by itself if any of these updates fail.
    const float invSize[] = { 1.f / width, 1.f / height };
    const bool hasRayGrid = (rayAvailable || R.bGlassReflections) && h.vec2RayReflectionInvSize &&
        SUCCEEDED(effect->SetFloatArray(h.vec2RayReflectionInvSize, invSize, 2));
    const auto stamp = RenderScene::PackReflectionStamp(R.nRTReflectionFrame);
    const bool rtOn = rayAvailable && hasRayGrid && h.RayReflectionsTex2D && h.rayFrameStamp &&
        h.fUseRayReflections && SUCCEEDED(effect->SetFloatArray(h.rayFrameStamp, stamp.rgb, 3)) &&
        SUCCEEDED(effect->SetTexture(h.RayReflectionsTex2D, R.RayWorldTexture()));
    if (!rtOn && h.RayReflectionsTex2D) effect->SetTexture(h.RayReflectionsTex2D, nullptr);
    if ((!rtOn && !ssrOn) || (h.fUseRayReflections && FAILED(effect->SetFloat(h.fUseRayReflections, rtOn ? 1.f : 0.f))))
    {
        discard();
        return;
    }

    // _DEFERRED_GBUFFER_2_ is (specular intensity, gloss, AO). Gloss decides what reflects:
    // car paint sits around 0.8, roads and walls around 0.2-0.35. Car paint stores almost no
    // specular intensity here, so that channel is not used.
    const bool hasSpecular = R.mSpecularRT && R.mSpecularRT->mD3DTexture;
    effect->SetTexture(h.SpecularTex2D, hasSpecular ? R.mSpecularRT->mD3DTexture : nullptr);
    effect->SetFloat(h.fGlossBoost, hasSpecular ? R.fSSRGlossBoost : 0.0f);
    effect->SetFloat(h.fGlossCutoff, hasSpecular ? R.fSSRGlossCutoff : -1.0f);

    // Last frame's camera, which the scene history and the accumulation were rendered with
    ViewToClipRows(vp, R.SSRReprojRows);
    if (!BindReprojection(effect, h, R.SSRReprojRows))
    {
        discard();
        return;
    }
    R.bSSRReprojValid = true;

    effect->SetFloat(h.fMaxDistance, R.fSSRMaxDistance);
    effect->SetFloat(h.fThickness, R.fSSRThickness);
    effect->SetFloat(h.fEdgeFade, R.fSSREdgeFade);
    effect->SetFloat(h.fIntensity, R.fSSRIntensity);
    // The hybrid water pass temporarily overrides this when it can fill hidden hits.
    effect->SetFloat(h.fPassThinObjects, R.bSSRPassThinObjects ? 1.0f : 0.0f);
    effect->SetFloat(h.fStepJitter, R.bSSRStepJitter ? 1.0f : 0.0f);
    effect->SetFloat(h.fStepsPerPixel, 1.0f / (R.fSSRStepPixels * (1.0f + 0.5f * RenderScale::EffectPressure())));
    // Water shares these settings. Never leave it sampling an old half-depth
    // texture when the opaque pass runs only the DXR resolve.
    bool fullDepth = !ssrOn || !targets[Layout::MarchDepth].surface;
    const bool fillEnabled = ssrOn && wantFill && targets[Layout::Fill].surface;
    const bool gate = fillEnabled && wantNeighbours && R.fSSRNeighbourFillMinDistance > 0.0f;
    auto* distanceSurf = targets[Layout::Distance].surface;
    auto* distanceTex = targets[Layout::Distance].texture;
    bool temporal = ssrOn && wantHistory && distanceSurf && work.HasHistoryPair();
    SetNoiseOffset(effect, temporal && R.bSSRTemporalJitter);
    effect->SetFloat(h.fTowardCamera, R.fSSRTowardCamera);
    effect->SetFloat(h.fReflectionBlur, R.fSSRReflectionBlur);
    effect->SetFloat(h.fDistanceFade, R.fSSRDistanceFade);
    effect->SetFloat(h.fFallback, fillEnabled ? R.fSSRFallback : 0.0f);
    effect->SetFloat(h.fNeighbourFill, fillEnabled ? R.fSSRNeighbourFill : 0.0f);
    // Car bodies: SSR's colour in the units of the game's parabolic map, see fSSRVehicleUnits (last frame's c39.w).
    auto* materialIds = R.mMaterialIdRT ? R.mMaterialIdRT->mD3DTexture : nullptr;
    const bool vehicleUnits = SUCCEEDED(effect->SetTexture(h.SkinIDTex2D, materialIds)) && materialIds;
    effect->SetFloat(h.fVehicleScale, vehicleUnits ? R.VehicleReflectionScale() : 1.0f);
    // Debug view 3 has SSRTrace_PS write where its rays hit in place of the hit, and SSR_PS pass it on.
    const auto rayView = Upscaler::RayReflectionView.load();
    effect->SetFloat(h.fDebugMode, rtOn && (rayView == 6u || rayView == 7u || rayView == 8u) ? -1.f : float(R.SSRDebugMode()));

    // World to reconstruction space rotation, for the G-buffer normals and the debug view.
    const D3DXMATRIX& viewInv = *(const D3DXMATRIX*)vp->mViewInverseMatrix;
    {
        D3DXVECTOR4 toView[3];
        WorldToViewRows(vp, toView);
        effect->SetVectorArray(h.vec4WaterToView, toView, 3);
    }
    const bool hasNormals = R.mNormalRT && R.mNormalRT->mD3DTexture;
    effect->SetTexture(h.NormalTex2D, hasNormals ? R.mNormalRT->mD3DTexture : nullptr);
    effect->SetFloat(h.fUseGBufferNormals, (hasNormals && R.bSSRGBufferNormals) ? 1.0f : 0.0f);
    if (h.verticalFinish)
    {
        const auto finish = R.FacadeFinish();
        effect->SetFloatArray(h.verticalFinish, finish.data(), 4);
    }
    // How wet the ground is, as the wet ground pass has it (RenderWetGround, which runs at the end
    // of the G-buffer pass every frame and keeps it up to date even while it draws nothing): it
    // follows CWeather::Rain over WetGroundWetting and WetGroundDrying seconds. Taken from the rain
    // itself, a shower turned on had SSR mirror the whole road at once, half a minute before the
    // ground pass made it wet.
    // Telling ground from walls takes the G-buffer normals, and the gloss the specular one.
    const bool wetGround = R.fSSRWetGround > 0.0f && hasNormals && hasSpecular;
    effect->SetFloat(h.fWetness, wetGround ? R.fWetness : 0.0f);
    effect->SetFloat(h.fWetGroundBoost, R.fSSRWetGround);
    const bool wetMask = hasNormals && R.wetMaskFrame && R.wetMaskFrame == FrameHistory::Frame();
    const float wetScales[] = { R.fWetPuddleReflection, R.fWetFilmReflection, wetMask ? 1.0f : 0.0f };
    effect->SetFloatArray(h.wetReflectionScale, wetScales, 3);
    effect->SetTexture(h.WetMaskTex2D, wetMask ? R.wetMask.texture : nullptr);
    const bool rayClouds = rtOn && R.fGameReflectionScale > 0.0f && hasNormals && R.VolumetricCloudsOn() &&
        R.bVolumetricCloudsReflections && R.fVolumetricCloudsReflectionBrightness > 0.0f &&
        R.RayCloudTex && R.rayCloudSize && R.nRayCloudFrame && R.nRayCloudFrame == R.nRTReflectionFrame &&
        SUCCEEDED(effect->SetTexture(h.RayCloudTex2D, R.RayCloudTex));
    if (h.fineReflections) effect->SetFloat(h.fineReflections, R.fineReflections ? 1.f : 0.f);
    if (rayClouds)
    {
        const float texel = 1.f / float(R.rayCloudSize);
        const float offset[] = { 2.f * texel, texel };
        effect->SetFloatArray(h.vec2RayCloudOffset, offset, 2);
    }
    // The vehicle environment already includes these clouds. The SSR
    // resolve must leave both colour and coverage of open sky untouched.
    const bool carClouds = GtaIV::ExteriorHemisphere::HasVehicleClouds(
        FrameHistory::Frame(), R.carCloudFrame, R.bInteriorScene, vehicleUnits);
    const float brightness = rayClouds ? R.fVolumetricCloudsReflectionBrightness : 0.0f;
    const float cloudBrightness[] = { brightness, carClouds ? 0.f : brightness };
    effect->SetFloatArray(h.vec2RayCloudBrightness, cloudBrightness, 2);
    if (rayClouds && SSRTrace::Active())
        SSRTrace::Line("ssr clouds: scene %u, exterior %u, hemisphere %u, vehicle uses exterior %d",
            FrameHistory::Frame(), R.carCloudFrame, R.nRayCloudFrame, int(carClouds));

    UINT passes = 0;
    bool resolved = false;
    IDirect3DTexture9* trace = ssrOn ? targets[Layout::Trace].texture : R.TransparentTex();
    if (trace && SUCCEEDED(effect->SetTechnique(h.techSSR)) && SUCCEEDED(effect->Begin(&passes, D3DXFX_DONOTSAVESTATE)))
    {
        auto draw = [&](UINT pass, IDirect3DSurface9* target, IDirect3DSurface9* secondary = nullptr)
        {
            if (!target || pass >= passes || FAILED(pDevice->SetRenderTarget(0, target))) return false;
            SecondTarget second(pDevice, secondary);
            const bool ok = (!secondary || second) && DrawBoundEffectPass(pDevice, effect, pass, screenQuad);
            if (SSRTrace::Active())
                SSRTrace::Line("ssr: pass %u of %u into %p, drawn %d", pass, passes, static_cast<void*>(target), int(ok));
            return ok;
        };
        bool traceOk = !ssrOn;
        bool neighbours = fillEnabled && wantNeighbours;
        // The depth the march steps through, at half the full size whatever size SSR runs at;
        // timed with the march. Skipped in DXR-only mode (SSR off, RayTracedReflections on).
        if (ssrOn)
        {
            ProfilerMark(pDevice, kProfSSRTrace, true);
            bool gridReady = true;
            if (!fullDepth)
            {
                const auto march = work.layout.size[Layout::MarchDepth];
                const bool sized = half || setPassSize(float(march.width), float(march.height));
                fullDepth = !sized || !draw(4, targets[Layout::MarchDepth].surface);
                if (!half) gridReady = setPassSize(width, height);
            }
            if (FAILED(effect->SetTexture(h.MarchDepthTex2D, fullDepth ? nullptr : targets[Layout::MarchDepth].texture)))
                fullDepth = true;
            bool marchReady = gridReady && SUCCEEDED(effect->SetFloat(h.fMarchFullDepth, fullDepth ? 1.0f : 0.0f));

            // Before denoising, its target is free for short paint-to-window rays.
            // A missing replay, camera cut or resize must not reuse stale hits.
            bool glass = false;
            const bool canTraceGlass = marchReady && hasRayGrid && passes > 5 && vehicleUnits && R.bGlassReflections &&
                h.vehicleGlassTex && h.useVehicleGlass && filterSurface && filterTexture;
            auto* previousGlass = R.vehicleGlass.targets[0].texture;
            if (canTraceGlass && RenderSkip::glassReplays && previousGlass && R.vehicleGlassFrame == R.nSSRHistoryFrame &&
                FrameHistory::CanReproject(R.vehicleGlassFrame))
            {
                const bool accumulateGlass = temporal && FrameHistory::CanReproject(work.historyFrame);
                glass = SUCCEEDED(effect->SetFloat(h.fTemporalBlend, accumulateGlass ? R.fSSRTemporalBlend : 0.0f)) &&
                    SUCCEEDED(effect->SetTexture(h.vehicleGlassTex, previousGlass)) && draw(5, filterSurface);
            }
            if (FAILED(effect->SetTexture(h.vehicleGlassTex, glass ? filterTexture : nullptr))) glass = false;
            if (h.useVehicleGlass && FAILED(effect->SetFloat(h.useVehicleGlass, glass ? 1.f : 0.f)))
                marchReady = false;

            // The march also writes how far its rays went, for the accumulation and the fill's distance gate.
            bool distances = false;
            if (marchReady && (temporal || gate) && distanceSurf && distanceTex)
                distances = draw(0, targets[Layout::Trace].surface, distanceSurf);
            traceOk = distances || (marchReady && draw(0, targets[Layout::Trace].surface));
            // A driver may accept R16F allocation but reject this MRT combination.
            // Retire it on the next layout change, outside the active effect.
            if (traceOk && (temporal || gate) && distanceSurf && !distances && *R.scalarDistance)
                R.scalarDistance = false;
            temporal = temporal && distances;
            if (traceOk && canTraceGlass) R.vehicleGlassRequestFrame = FrameHistory::Frame();
            effect->SetTexture(h.vehicleGlassTex, nullptr);
            ProfilerMark(pDevice, kProfSSRTrace, false);
            const bool distanceBound = SUCCEEDED(effect->SetTexture(h.SSRHitDistTex2D, gate && distances ? distanceTex : nullptr));
            if (gate && (!distances || !distanceBound))
            {
                neighbours = false;
                effect->SetFloat(h.fNeighbourFill, 0.0f);
            }
            effect->SetFloat(h.fFillMinDistance, gate && neighbours ? R.fSSRNeighbourFillMinDistance / (std::max)(R.fSSRMaxDistance, 0.01f) : 0.0f);
        }
        else
        {
            // Only water will march. Its setup must not inherit a stale
            // half-depth selection when the full-depth flag fails.
            R.bSSRReprojValid = SUCCEEDED(effect->SetFloat(h.fMarchFullDepth, 1.0f));
            effect->SetTexture(h.MarchDepthTex2D, nullptr);
        }

        // The effect retains texture parameters across techniques. A failed
        // bind must not publish the previous pass as this frame's trace.
        traceOk = traceOk && SUCCEEDED(effect->SetTexture(h.SSRResultTex2D, trace));
        if (ssrOn && traceOk && rtOn)
        {
            // Half-size SSR already has one confidence per guide cell.
            // Full-size SSR needs the minimum across all covered pixels.
            bool ready = half;
            if (!half && targets[Layout::HalfGuide].surface)
            {
                const auto guide = work.layout.size[Layout::HalfGuide];
                screenQuad = ScreenQuad::Full(float(guide.width), float(guide.height));
                ready = draw(6, targets[Layout::HalfGuide].surface);
                screenQuad = ScreenQuad::Full(width, height);
            }
            if (ready) work.guideFrame = FrameHistory::Frame();
        }
        IDirect3DTexture9* fill = nullptr;
        if (fillEnabled && traceOk && (R.fSSRFallback > 0.0f || neighbours))
        {
            ProfilerScope timed(pDevice, kProfSSRFill);
            if (draw(1, targets[Layout::Fill].surface))
                fill = targets[Layout::Fill].texture;
            effect->SetTexture(h.SSRHitDistTex2D, nullptr);
            if (fill && filterSurface && neighbours)
            {
                IDirect3DSurface9* surfs[2] = { filterSurface, targets[Layout::Fill].surface };
                IDirect3DTexture9* texs[2] = { filterTexture, fill };
                for (int step = 0; step < 2; ++step)
                {
                    if (FAILED(effect->SetTexture(h.SSRFallbackTex2D, fill))) break;
                    effect->SetFloat(h.fSpreadRadius, step ? 36.0f : 18.0f);
                    if (!draw(2, surfs[step])) break;
                    fill = texs[step];
                }
            }
        }
        if (FAILED(effect->SetTexture(h.SSRFallbackTex2D, fill)) || !fill)
        {
            effect->SetFloat(h.fFallback, 0.0f);
            effect->SetFloat(h.fNeighbourFill, 0.0f);
        }
        ProfilerMark(pDevice, kProfSSRResolve, true);
        resolved = traceOk && draw(3, ssrSurf);
        ProfilerMark(pDevice, kProfSSRResolve, false);
        if (FAILED(effect->End())) resolved = false;
    }
    effect->SetTexture(h.WetMaskTex2D, nullptr);
    effect->SetTexture(h.RayCloudTex2D, nullptr);
    if (!resolved)
    {
        discard();
        return;
    }

    // The helper already denoised the DXR-only result.
    bool denoised = false;
    if (ssrOn && R.fSSRDenoiseRadius > 0.0f && filterSurface && filterTexture && h.techSSRDenoise)
    {
        const bool bound = SUCCEEDED(effect->SetTexture(h.SSRResultTex2D, ssrTex)) &&
                           SUCCEEDED(effect->SetTexture(h.SSRFallbackTex2D, trace));
        const auto denoise = BindSurfaceDenoise(effect, half, rtOn ? 2.0f : 1.0f, depth);
        SSRTrace::Contents(pDevice, "denoise input", ssrTex);
        denoised = bound && DrawEffectPass(pDevice, effect, denoise, filterSurface, passWidth, passHeight, kProfSSRDenoise);
        effect->SetTexture(h.SSRFallbackTex2D, nullptr);
        if (denoised) SSRTrace::Contents(pDevice, "denoise output", filterTexture);
    }
    IDirect3DTexture9* ssrResult = denoised ? filterTexture : ssrTex;

    if (temporal)
    {
        const int next = work.historyIndex ^ 1;
        const auto& previous = work.History(work.historyIndex);
        const auto& current = work.History(next);
        const bool history = FrameHistory::CanReproject(work.historyFrame);
        const bool bound = SUCCEEDED(effect->SetFloat(h.fTemporalBlend, history ? R.fSSRTemporalBlend : 0.0f)) &&
                           SUCCEEDED(effect->SetFloat(h.fTemporalAnySurface, 0.0f)) &&
                           SUCCEEDED(effect->SetTexture(h.SSRResultTex2D, ssrResult)) &&
                           SUCCEEDED(effect->SetTexture(h.SSRAccumTex2D, previous.texture)) &&
                           SUCCEEDED(effect->SetTexture(h.SSRHitDistTex2D, distanceTex));
        if (SSRTrace::Active())
        {
            SSRTrace::Line("ssr temporal: input %s, history %s of scene %u, reprojects %d, motion %p, into %s",
                SSRTrace::TextureName(ssrResult).c_str(), SSRTrace::TextureName(previous.texture).c_str(),
                unsigned(work.historyFrame), int(history), static_cast<void*>(history ? FrameHistory::MotionVectors() : nullptr),
                SSRTrace::TextureName(current.texture).c_str());
            SSRTrace::Contents(pDevice, "temporal input", ssrResult);
            SSRTrace::Contents(pDevice, "temporal history", previous.texture);
        }
        temporal = bound && DrawEffectPass(pDevice, effect, h.techSSRTemporal, current.surface,
                                           passWidth, passHeight, kProfSSRTemporal);
        if (temporal)
        {
            ssrResult = current.texture;
            work.historyIndex = next;
        }
    }
    work.historyFrame = temporal ? FrameHistory::Frame() : 0;
    R.SSRResult = ssrResult;
    if (SSRTrace::Active())
    {
        SSRTrace::Line("ssr: done, half %d denoised %d temporal %d result %s, history this frame %d",
            int(half), int(denoised), int(temporal), SSRTrace::TextureName(ssrResult).c_str(), int(R.bSSRHistoryThisFrame));
        SSRTrace::Contents(pDevice, "trace", trace);
        SSRTrace::Contents(pDevice, "resolve", ssrTex);
        SSRTrace::Contents(pDevice, "result", ssrResult);
        SSRTrace::readbacksLeft.fetch_sub(1);
    }

    const int debugMode = R.SSRDebugMode();
    if (debugMode && debugMode < R.kGlassDebugMode && R.SSRDebugSurf && h.techSSRDebug && hasNormals &&
        (!half || setPassSize(width, height)))
    {
        // View 3 reads where the rays hit straight from the march: smoothing and accumulation
        // would average the positions of neighbouring hits into places no ray went.
        effect->SetTexture(h.SSRResultTex2D, debugMode == 3 ? ssrTex : ssrResult);
        effect->SetFloat(h.fDebugMode, float(debugMode));

        R.bSSRDebugValid = DrawEffectPass(pDevice, effect, h.techSSRDebug, R.SSRDebugSurf, width, height, kProfSSRDebug);
    }

    // Camera for the car glass shaders, which draw after lighting.
    if (R.bGlassReflections && FrameHistory::CanReproject(R.nSSRHistoryFrame))
    {
        const auto glassProjection = TextureProjection(proj);
        const float params[20] =
        {
            proj._11, proj._22, glassProjection._31, glassProjection._32,
            proj._34, R.fGlassReflectionsThickness, R.fGlassReflectionsLength, 12345.0f,
            viewInv.m[0][0], viewInv.m[0][1], viewInv.m[0][2], debugMode == R.kGlassDebugMode ? 1.0f : 0.0f,
            viewInv.m[1][0], viewInv.m[1][1], viewInv.m[1][2], height * 0.5f,
            vp->mNearClip, log2f(vp->mFarClip / vp->mNearClip), R.bGlassStepJitter ? 1.0f : 0.0f, R.fSSRTowardCamera,
        };
        memcpy(R.GlassParams, params, sizeof(params));
        R.bGlassFrameValid = true;
    }
    R.bSSRValidThisFrame = true;
}

// Replaces the finished frame with the SSR debug view chosen in the graphics menu.
export void DrawSSRDebugOverlay()
{
    auto& R = PostFxResources;
    SSRTrace::Line("debug overlay: valid %d", int(R.bSSRDebugValid));
    if (!R.bSSRDebugValid || !R.SSRDebugTex || !R.SSREffect || !R.SSREffectHandles.techSSRDebugCopy)
        return;
    R.bSSRDebugValid = false;

    IDirect3DDevice9* pDevice = rage::grcDevice::GetD3DDevice();
    if (!pDevice)
        return;

    IDirect3DSurface9* rt0 = nullptr;
    if (FAILED(pDevice->GetRenderTarget(0, &rt0)) || !rt0)
        return;
    D3DSURFACE_DESC desc = {};
    rt0->GetDesc(&desc);
    const float width = float(desc.Width);
    const float height = float(desc.Height);

    ScreenSpacePass state(pDevice, kSSRRenderStates);
    const D3DVIEWPORT9 viewport{ 0, 0, desc.Width, desc.Height, 0.0f, 1.0f };
    if (!state || FAILED(pDevice->SetViewport(&viewport)))
    {
        SAFE_RELEASE(rt0);
        return;
    }

    const ScreenQuad screenQuad = ScreenQuad::Full(width, height);

    auto& h = R.SSREffectHandles;
    ID3DXEffect* effect = R.SSREffect;
    effect->SetTexture(h.DebugTex2D, R.SSRDebugTex);
    UINT passes = 0;
    if (SUCCEEDED(effect->SetTechnique(h.techSSRDebugCopy)) && SUCCEEDED(effect->Begin(&passes, D3DXFX_DONOTSAVESTATE)))
    {
        if (passes) DrawBoundEffectPass(pDevice, effect, 0, screenQuad);
        effect->End();
    }
    effect->SetTexture(h.DebugTex2D, nullptr);

    SAFE_RELEASE(rt0);
}
