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

// Copy the native exterior map before the engine releases its INTZ attachment.
// The matrix in c12..15 is gViewInverse of the paraboloid draw (gta_default VS9).
export void CaptureRayEnvironment(IDirect3DTexture9* color, const float (*geometryView)[4])
{
    auto& R = PostFxResources;
    auto* effect = R.SSREffect;
    const auto& h = R.SSREffectHandles;
    if (!R.bRTEnvironment || !R.RTReflectionsEnabled() || R.bInteriorScene || !color ||
        !R.RTEnvironmentSurf || !effect || !h.techEnvironment || !h.EnvironmentDepthTex2D || !h.EnvironmentColorTex2D) return;
    if (R.environmentFrame && R.environmentFrame == FrameHistory::Frame()) return;
    R.environmentFrame = 0;
    auto* device = rage::grcDevice::GetD3DDevice();
    if (!device) return;
    auto* real = RealDevice(device);
    float view[4][4];
    if (!real) return;
    if (geometryView) std::memcpy(view, geometryView, sizeof(view));
    else if (FAILED(real->GetVertexShaderConstantF(12, view[0], 4))) return;
    GtaIV::ExteriorHemisphere hemisphere;
    if (!hemisphere.Read(view)) return;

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

    SavedVertexInput input(device);
    SavedTargets targets(device);
    SavedShaders shaders(device);
    SavedTextures textures(device);
    SavedFullscreenConstants constants(device);
    AppliedRenderStates states(device, kSSRRenderStates);
    constexpr RenderStateValue extra[] = {{D3DRS_SCISSORTESTENABLE, FALSE}, {D3DRS_SRGBWRITEENABLE, FALSE}};
    AppliedRenderStates overrides(device, extra);
    AppliedSamplerStates samplers(device);
    UINT passes = 0;
    bool ok = false;
    if (SUCCEEDED(device->SetDepthStencilSurface(nullptr)) && SUCCEEDED(device->SetRenderTarget(0, R.RTEnvironmentSurf)) &&
        SUCCEEDED(device->SetStreamSource(0, nullptr, 0, 0)) && SUCCEEDED(device->SetVertexDeclaration(nullptr)) &&
        SUCCEEDED(device->SetFVF(kScreenVertexFVF)) && SUCCEEDED(effect->SetTexture(h.EnvironmentColorTex2D, color)) &&
        SUCCEEDED(effect->SetTexture(h.EnvironmentDepthTex2D, radial)) && SUCCEEDED(effect->SetTechnique(h.techEnvironment)) &&
        SUCCEEDED(effect->Begin(&passes, D3DXFX_DONOTSAVESTATE)))
    {
        if (SUCCEEDED(effect->BeginPass(0)))
        {
            if (SUCCEEDED(effect->CommitChanges()))
            {
                BindEffectSamplers(device, effect);
                constexpr float side = float(Upscaler::EnvironmentSide);
                ok = SUCCEEDED(ScreenQuad::Full(side, side).Draw(device));
            }
            effect->EndPass();
        }
        effect->End();
    }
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

// Only change storage when a setting changes the required grid. A cut
// or a frame handled by the helper invalidates history but keeps the pool.
static bool PrepareSSRTargets(IDirect3DDevice9* device, const Layout& plan)
{
    auto& R = PostFxResources;
    auto& work = R.reflectionWork;
    if (work.layout != plan)
    {
        // End leaves texture parameters alive. Let go before allocating
        // replacements so a quality switch does not retain the old pool.
        const auto& h = R.SSREffectHandles;
        if (R.SSREffect)
            for (auto handle : { h.SSRResultTex2D, h.SSRAccumTex2D, h.SSRHitDistTex2D, h.SSRFallbackTex2D, h.MarchDepthTex2D })
                if (handle) R.SSREffect->SetTexture(handle, nullptr);
        for (int i = 0; i < Layout::Count; ++i)
            if (work.layout.size[i] != plan.size[i]) work.targets[i].Release();
        work.layout = plan;
        work.historyFrame = work.failedAt = 0;
    }
    else if (!work.failedAt || PassTargetCoolingDown(work.failedAt))
        return work.targets[Layout::Trace].surface && (!plan.Half() || work.targets[Layout::HalfResolve].surface);

    work.failedAt = 0;
    for (int i = 0; i < Layout::Count; ++i)
    {
        const auto size = plan.size[i];
        auto& target = work.targets[i];
        if (!size.width || target.surface) continue;
        const auto format = i == Layout::MarchDepth ? D3DFMT_R32F : D3DFMT_A16B16G16R16F;
        if (CreatePassTarget(device, size.width, size.height, target.texture, target.surface, format))
            continue;
        work.failedAt = GetTickCount();
        // Keep DXR available when the trace or the half-size resolve fails.
        // Missing optional outputs disable only their respective passes.
        if (i == Layout::Trace || i == Layout::HalfResolve) return false;
    }
    return plan.size[Layout::Trace].width != 0;
}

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
    const bool enabled = R.SSREnabled() && R.fSSRIntensity > 0.0f;
    if (!enabled && work.layout.size[Layout::Trace].width)
        PrepareSSRTargets(nullptr, {});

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
        R.bSSRReprojValid = false;
        R.SSRResult = R.TransparentTex();
        if (!R.SSRResult && R.SSRTex && SUCCEEDED(pDevice->ColorFill(R.SSRSurf, nullptr, 0)))
            R.SSRResult = R.SSRTex->mD3DTexture;
    };

    const bool rtOn = R.RTReflectionsEnabled() && R.bRTReflectionValid && R.RTReflectionTex &&
                      R.RTReflectionTex->mD3DTexture && FrameHistory::CanReproject(R.nRTReflectionFrame);
    bool ssrOn = enabled && !(rtOn && R.HelperScreenEffect(R.ScreenReflection)) && FrameHistory::CanReproject(R.nSSRHistoryFrame);
    if (!ssrOn && !rtOn)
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
        const auto plan = Layout::Plan(scene.Width, scene.Height, {
            .half = R.SSRHalfRes(), .guide = R.RTReflectionsEnabled(), .halfDepth = !R.SSRMarchFullDepth(),
            .smoothing = R.fSSRDenoiseRadius > 0.0f, .glass = R.bGlassReflections, .fallback = R.fSSRFallback > 0.0f,
            .neighbours = wantNeighbours, .distanceGate = R.fSSRNeighbourFillMinDistance > 0.0f, .temporal = wantHistory
        });
        ssrOn = R.SSRHistoryTex && R.SSRHistoryTex->mD3DTexture && PrepareSSRTargets(pDevice, plan);
        if (!ssrOn && !rtOn)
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

    SavedVertexInput savedVertexInput(pDevice);
    SavedFrameTargets savedTargets(pDevice);
    if (!savedTargets.DetachSecondary() || FAILED(pDevice->SetFVF(kScreenVertexFVF)))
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
        SetTargetSize(effect, h, proj, w, hgt);
    };
    setPassSize(passWidth, passHeight);

    effect->SetTexture(h.DepthTex2D, depth);
    effect->SetTexture(h.HistoryTex2D, ssrOn ? R.SSRHistoryTex->mD3DTexture : nullptr);
    BindMotionVectors(effect, ssrOn || rtOn);
    // Last frame's fog pass copied this depth along with the history; this frame's has not
    // run yet.
    BindHistoryDepth(effect, h);

    // _DEFERRED_GBUFFER_2_ is (specular intensity, gloss, AO). Gloss decides what reflects:
    // car paint sits around 0.8, roads and walls around 0.2-0.35. Car paint stores almost no
    // specular intensity here, so that channel is not used.
    bool hasSpecular = R.mSpecularRT && R.mSpecularRT->mD3DTexture;
    if (hasSpecular)
        effect->SetTexture(h.SpecularTex2D, R.mSpecularRT->mD3DTexture);
    effect->SetFloat(h.fGlossBoost, hasSpecular ? R.fSSRGlossBoost : 0.0f);
    effect->SetFloat(h.fGlossCutoff, hasSpecular ? R.fSSRGlossCutoff : -1.0f);

    SetDepthRange(effect, h, vp->mNearClip, vp->mFarClip);

    // Last frame's camera, which the scene history and the accumulation were rendered with
    D3DXMATRIX prevViewProj;
    if (FrameHistory::Previous().Valid)
        prevViewProj = FrameHistory::Previous().ViewProjection;
    else
        MatrixMultiply(prevViewProj, *(const D3DXMATRIX*)vp->mViewMatrix, *(const D3DXMATRIX*)vp->mProjectionMatrix);

    D3DXVECTOR4 reprojRows[4];
    ViewToClipRows(vp, prevViewProj, reprojRows);
    effect->SetVectorArray(h.vec4ViewToPrevClip, reprojRows, 4);
    memcpy(R.SSRReprojRows, reprojRows, sizeof(reprojRows));
    R.bSSRReprojValid = true;

    effect->SetFloat(h.fMaxDistance, R.fSSRMaxDistance);
    effect->SetFloat(h.fThickness, R.fSSRThickness);
    effect->SetFloat(h.fEdgeFade, R.fSSREdgeFade);
    effect->SetFloat(h.fIntensity, R.fSSRIntensity);
    // With DXR active, treat thick occluders as SSR misses so DXR fills their hidden side instead of SSR punching through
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
    bool temporal = ssrOn && wantHistory && distanceSurf && targets[Layout::History0].surface && targets[Layout::History1].surface;
    SetNoiseOffset(effect, temporal && R.bSSRTemporalJitter);
    effect->SetFloat(h.fTowardCamera, R.fSSRTowardCamera);
    effect->SetFloat(h.fReflectionBlur, R.fSSRReflectionBlur);
    effect->SetFloat(h.fDistanceFade, R.fSSRDistanceFade);
    effect->SetFloat(h.fFallback, fillEnabled ? R.fSSRFallback : 0.0f);
    effect->SetFloat(h.fNeighbourFill, fillEnabled ? R.fSSRNeighbourFill : 0.0f);
    // Car bodies: SSR's colour in the units of the game's parabolic map, see fSSRVehicleUnits (last frame's c39.w).
    const bool vehicleUnits = R.mMaterialIdRT && R.mMaterialIdRT->mD3DTexture;
    effect->SetTexture(h.SkinIDTex2D, vehicleUnits ? R.mMaterialIdRT->mD3DTexture : nullptr);
    effect->SetFloat(h.fVehicleScale, vehicleUnits ? R.VehicleReflectionScale() : 1.0f);
    // Debug view 3 has SSRTrace_PS write where its rays hit in place of the hit, and SSR_PS pass it on.
    const auto rayView = Upscaler::RayReflectionView.load();
    effect->SetFloat(h.fDebugMode, rtOn && (rayView == 6u || rayView == 7u) ? -1.f : float(R.SSRDebugMode()));

    // World to reconstruction space rotation, for the G-buffer normals and the debug view.
    const D3DXMATRIX& viewInv = *(const D3DXMATRIX*)vp->mViewInverseMatrix;
    {
        D3DXVECTOR4 toView[3];
        WorldToViewRows(vp, toView);
        effect->SetVectorArray(h.vec4WaterToView, toView, 3);
    }
    const bool hasNormals = R.mNormalRT && R.mNormalRT->mD3DTexture;
    if (hasNormals)
        effect->SetTexture(h.NormalTex2D, R.mNormalRT->mD3DTexture);
    effect->SetFloat(h.fUseGBufferNormals, (hasNormals && R.bSSRGBufferNormals) ? 1.0f : 0.0f);
    // How wet the ground is, as the wet ground pass has it (RenderWetGround, which runs at the end
    // of the G-buffer pass every frame and keeps it up to date even while it draws nothing): it
    // follows CWeather::Rain over WetGroundWetting and WetGroundDrying seconds. Taken from the rain
    // itself, a shower turned on had SSR mirror the whole road at once, half a minute before the
    // ground pass made it wet.
    // Telling ground from walls takes the G-buffer normals, and the gloss the specular one.
    const bool wetGround = R.fSSRWetGround > 0.0f && hasNormals && hasSpecular;
    effect->SetFloat(h.fWetness, wetGround ? R.fWetness : 0.0f);
    effect->SetFloat(h.fWetGroundBoost, R.fSSRWetGround);
    const float wetScales[] = { R.fWetPuddleReflection, R.fWetFilmReflection, R.wetMaskValid && hasNormals ? 1.0f : 0.0f };
    effect->SetFloatArray(h.wetReflectionScale, wetScales, 3);
    effect->SetTexture(h.WetMaskTex2D, R.wetMaskValid ? R.WetMaskTex : nullptr);
    const bool rayClouds = rtOn && R.fGameReflectionScale > 0.0f && hasNormals && R.VolumetricCloudsOn() && R.bVolumetricCloudsReflections &&
                           R.RayCloudTex && R.rayCloudSize && R.nRayCloudFrame && R.nRayCloudFrame == R.nRTReflectionFrame;
    effect->SetTexture(h.RayCloudTex2D, rayClouds ? R.RayCloudTex : nullptr);
    if (h.fineReflections) effect->SetFloat(h.fineReflections, R.fineReflections ? 1.f : 0.f);
    if (rayClouds)
    {
        const float texel = 1.f / float(R.rayCloudSize);
        const float offset[] = { 2.f * texel, texel };
        effect->SetFloatArray(h.vec2RayCloudOffset, offset, 2);
    }
    effect->SetFloat(h.fRayCloudBrightness, rayClouds ? R.fVolumetricCloudsReflectionBrightness : 0.0f);
    if (h.RayReflectionsTex2D)
        effect->SetTexture(h.RayReflectionsTex2D, rtOn ? R.RTReflectionTex->mD3DTexture : nullptr);
    if (h.fUseRayReflections)
        effect->SetFloat(h.fUseRayReflections, rtOn ? 1.0f : 0.0f);
    if (rtOn)
    {
        const auto frame = R.nRTReflectionFrame;
        const float stamp[] = { float(frame & 2047u), float((frame >> 11) & 2047u), float(frame >> 22) };
        effect->SetFloatArray(h.rayFrameStamp, stamp, 3);
    }
    if (h.vec2RayReflectionInvSize)
    {
        const float invSize[2] = { 1.0f / (std::max)(width, 1.0f), 1.0f / (std::max)(height, 1.0f) };
        effect->SetFloatArray(h.vec2RayReflectionInvSize, invSize, 2);
    }

    UINT passes = 0;
    SavedTextures savedTextures(pDevice);
    SavedShaders savedShaders(pDevice);
    SavedFullscreenConstants savedConstants(pDevice);
    AppliedRenderStates renderStates(pDevice, kSSRRenderStates);
    AppliedSamplerStates samplerStates(pDevice);
    if (!savedConstants.saved || !renderStates || !SetTextureBoth(pDevice, 3, nullptr))
    {
        discard();
        return;
    }
    bool resolved = false;
    IDirect3DTexture9* trace = ssrOn ? targets[Layout::Trace].texture : R.TransparentTex();
    if (trace && SUCCEEDED(effect->SetTechnique(h.techSSR)) && SUCCEEDED(effect->Begin(&passes, D3DXFX_DONOTSAVESTATE)))
    {
        auto draw = [&](UINT pass, IDirect3DSurface9* target)
        {
            const bool ok = target && pass < passes && SUCCEEDED(pDevice->SetRenderTarget(0, target)) &&
                            DrawBoundEffectPass(pDevice, effect, pass, screenQuad);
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
            if (!fullDepth)
            {
                const auto march = work.layout.size[Layout::MarchDepth];
                if (!half) setPassSize(float(march.width), float(march.height));
                fullDepth = !draw(4, targets[Layout::MarchDepth].surface);
                if (!half) setPassSize(width, height);
            }
            effect->SetTexture(h.MarchDepthTex2D, fullDepth ? nullptr : targets[Layout::MarchDepth].texture);
            effect->SetFloat(h.fMarchFullDepth, fullDepth ? 1.0f : 0.0f);

            // Before denoising, its target is free for short paint-to-window rays.
            // A missing replay, camera cut or resize must not reuse stale hits.
            bool glass = false;
            if (passes > 5 && RenderSkip::glassReplays && vehicleUnits && R.bGlassReflections && R.vehicleGlassTex &&
                filterSurface && filterTexture && R.vehicleGlassFrame == R.nSSRHistoryFrame &&
                FrameHistory::CanReproject(R.vehicleGlassFrame))
            {
                const bool accumulateGlass = temporal && FrameHistory::CanReproject(work.historyFrame);
                effect->SetFloat(h.fTemporalBlend, accumulateGlass ? R.fSSRTemporalBlend : 0.0f);
                effect->SetTexture(h.vehicleGlassTex, R.vehicleGlassTex);
                glass = draw(5, filterSurface);
            }
            effect->SetTexture(h.vehicleGlassTex, glass ? filterTexture : nullptr);
            effect->SetFloat(h.useVehicleGlass, glass ? 1.f : 0.f);

            // The march also writes how far its rays went, for the accumulation and the fill's distance gate.
            bool distances = false;
            if ((temporal || gate) && distanceSurf && distanceTex)
            {
                SecondTarget second(pDevice, distanceSurf);
                if (second) distances = draw(0, targets[Layout::Trace].surface);
            }
            traceOk = distances || draw(0, targets[Layout::Trace].surface);
            temporal = temporal && distances;
            effect->SetTexture(h.vehicleGlassTex, nullptr);
            ProfilerMark(pDevice, kProfSSRTrace, false);
            if (traceOk && rtOn && (half || (targets[Layout::HalfGuide].surface &&
                SUCCEEDED(pDevice->StretchRect(targets[Layout::Trace].surface, nullptr, targets[Layout::HalfGuide].surface,
                    nullptr, D3DTEXF_LINEAR)))))
                work.guideFrame = FrameHistory::Frame();
            if (gate && !distances)
            {
                neighbours = false;
                effect->SetFloat(h.fNeighbourFill, 0.0f);
            }
            effect->SetFloat(h.fFillMinDistance, gate && distances ? R.fSSRNeighbourFillMinDistance / (std::max)(R.fSSRMaxDistance, 0.01f) : 0.0f);
            effect->SetTexture(h.SSRHitDistTex2D, gate && distances ? distanceTex : nullptr);
        }
        else
        {
            effect->SetFloat(h.fMarchFullDepth, 1.0f);
            effect->SetTexture(h.MarchDepthTex2D, nullptr);
        }

        effect->SetTexture(h.SSRResultTex2D, trace);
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
                    effect->SetTexture(h.SSRFallbackTex2D, fill);
                    effect->SetFloat(h.fSpreadRadius, step ? 36.0f : 18.0f);
                    if (!draw(2, surfs[step])) break;
                    fill = texs[step];
                }
            }
        }
        if (!fill)
        {
            effect->SetFloat(h.fFallback, 0.0f);
            effect->SetFloat(h.fNeighbourFill, 0.0f);
        }
        effect->SetTexture(h.SSRFallbackTex2D, fill);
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
        effect->SetTexture(h.SSRResultTex2D, ssrTex);
        // The radius is in full size pixels, so the blur covers the same part of the screen.
        effect->SetFloat(h.fDenoiseRadius, half ? R.fSSRDenoiseRadius * 0.5f : R.fSSRDenoiseRadius);
        effect->SetTexture(h.SSRFallbackTex2D, trace);
        effect->SetFloat(h.fDenoiseSSROnly, rtOn ? 2.0f : 1.0f);
        SSRTrace::Contents(pDevice, "denoise input", ssrTex);
        denoised = DrawEffectPass(pDevice, effect, h.techSSRDenoise, filterSurface, passWidth, passHeight, kProfSSRDenoise);
        effect->SetTexture(h.SSRFallbackTex2D, nullptr);
        if (denoised) SSRTrace::Contents(pDevice, "denoise output", filterTexture);
    }
    IDirect3DTexture9* ssrResult = denoised ? filterTexture : ssrTex;

    if (temporal)
    {
        const int next = work.historyIndex ^ 1;
        const auto& previous = targets[Layout::History0 + work.historyIndex];
        const auto& current = targets[Layout::History0 + next];
        effect->SetTexture(h.SSRResultTex2D, ssrResult);
        effect->SetTexture(h.SSRAccumTex2D, previous.texture);
        effect->SetTexture(h.SSRHitDistTex2D, distanceTex);
        const bool history = FrameHistory::CanReproject(work.historyFrame);
        BindMotionVectors(effect, history);
        effect->SetFloat(h.fTemporalBlend, history ? R.fSSRTemporalBlend : 0.0f);
        effect->SetFloat(h.fTemporalAnySurface, 0.0f);
        if (SSRTrace::Active())
        {
            SSRTrace::Line("ssr temporal: input %s, history %s of scene %u, reprojects %d, motion %p, into %s",
                SSRTrace::TextureName(ssrResult).c_str(), SSRTrace::TextureName(previous.texture).c_str(),
                unsigned(work.historyFrame), int(history), static_cast<void*>(history ? FrameHistory::MotionVectors() : nullptr),
                SSRTrace::TextureName(current.texture).c_str());
            SSRTrace::Contents(pDevice, "temporal input", ssrResult);
            SSRTrace::Contents(pDevice, "temporal history", previous.texture);
        }
        temporal = DrawEffectPass(pDevice, effect, h.techSSRTemporal, current.surface,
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
    if (debugMode && debugMode < R.kGlassDebugMode && R.SSRDebugSurf && h.techSSRDebug && hasNormals)
    {
        if (half)
            setPassSize(width, height);
        // View 3 reads where the rays hit straight from the march: smoothing and accumulation
        // would average the positions of neighbouring hits into places no ray went.
        effect->SetTexture(h.SSRResultTex2D, debugMode == 3 ? ssrTex : ssrResult);
        effect->SetFloat(h.fDebugMode, float(debugMode));

        R.bSSRDebugValid = DrawEffectPass(pDevice, effect, h.techSSRDebug, R.SSRDebugSurf, width, height, kProfSSRDebug);
    }

    // Camera for the car glass shaders, which draw after lighting.
    if (R.bGlassReflections && FrameHistory::CanReproject(R.nSSRHistoryFrame))
    {
        const float params[20] =
        {
            proj._11, proj._22, proj._31, proj._32,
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

    // Put back in the reverse order as the function ends; the overlay draws into the target it found.
    SavedVertexInput savedVertexInput(pDevice);
    SavedTargets savedTargets(pDevice, false);
    SavedTextures savedTextures(pDevice);
    SavedShaders savedShaders(pDevice);
    SavedFullscreenConstants savedConstants(pDevice);
    AppliedRenderStates renderStates(pDevice, kSSRRenderStates);
    AppliedSamplerStates samplerStates(pDevice);

    pDevice->SetDepthStencilSurface(nullptr);
    pDevice->SetStreamSource(0, nullptr, 0, 0);
    pDevice->SetVertexDeclaration(nullptr);
    pDevice->SetFVF(kScreenVertexFVF);
    D3DVIEWPORT9 vpDesc = {};
    vpDesc.Width = desc.Width;
    vpDesc.Height = desc.Height;
    vpDesc.MaxZ = 1.0f;
    pDevice->SetViewport(&vpDesc);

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
