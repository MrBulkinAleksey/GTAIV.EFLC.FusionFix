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
    const bool cameraSky = R.CameraEnvironment();
    if (!R.bRTEnvironment || (!cameraSky && !R.RTReflectionsEnabled()) || R.bInteriorScene || !color ||
        !R.RTEnvironmentSurf || !effect || !h.techEnvironment || !h.EnvironmentDepthTex2D || !h.EnvironmentColorTex2D) return;
    if (!cameraSky && R.SkipReflectionCaptures())
    {
        R.environmentFrame = 0;
        return;
    }
    if (R.environmentFrame && R.environmentFrame == FrameHistory::Frame()) return;
    R.environmentFrame = 0;
    auto* device = rage::grcDevice::GetD3DDevice();
    if (!device) return;
    auto* real = RealDevice(device);
    float view[4][4];
    if (!real) return;
    if (geometryView) std::memcpy(view, geometryView, sizeof(view));
    else if (FAILED(real->GetVertexShaderConstantF(12, view[0], 4))) return;
    for (const auto& row : view)
        for (float v : row)
            if (!std::isfinite(v)) return;
    if (std::abs(view[2][2] + 1.f) > 0.001f || std::abs(view[0][2]) > 0.001f ||
        std::abs(view[1][2]) > 0.001f ||
        std::abs(view[2][0]) > 0.001f || std::abs(view[2][1]) > 0.001f ||
        std::abs(view[0][0]*view[0][0] + view[0][1]*view[0][1] - 1.f) > 0.002f ||
        std::abs(view[1][0]*view[1][0] + view[1][1]*view[1][1] - 1.f) > 0.002f ||
        std::abs(view[0][0]*view[1][0] + view[0][1]*view[1][1]) > 0.002f) return;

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

    RECT scissor{};
    const bool savedScissor = SUCCEEDED(real->GetScissorRect(&scissor));
    SavedVertexInput input(device);
    struct RestoreScissor
    {
        IDirect3DDevice9* device;
        const RECT* rect;
        ~RestoreScissor() { if (rect) device->SetScissorRect(rect); }
    } restore{device, savedScissor ? &scissor : nullptr};
    SavedTargets targets(device);
    SavedShaders shaders(device);
    SavedTextures textures(device);
    SavedShaderConstants constants(device);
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
    // Origin is 512 metres above the downward-facing view's eye.
    for (int i = 0; i < 3; ++i) R.environmentView[i] = view[3][i] - 512.f * view[2][i];
    for (int i = 0; i < 2; ++i)
    {
        R.environmentView[4+i] = view[0][i];
        R.environmentView[6+i] = -view[1][i]; // D3D texture V grows down
    }
    R.environmentFrame = FrameHistory::Frame();
    SSRTrace::Line("environment: frame %u, %ux%u INTZ, centre %.2f %.2f %.2f", R.environmentFrame,
        c.Width, c.Height, R.environmentView[0], R.environmentView[1], R.environmentView[2]);
}

// Screen space reflections (SSR.fx) before deferred lighting, and the debug view over the frame.

export void RenderScreenSpaceReflections()
{
    auto& R = PostFxResources;
    R.bSSRHistoryThisFrame = false;
    R.bWaterDoneThisFrame = false;
    R.waterGuideFrame = 0;
    R.SSRResult = nullptr;
    R.bSSRValidThisFrame = false;
    R.bSSRDebugValid = false;
    R.bSSRTraceHalfValid = false;
    R.bGlassFrameValid = false;
    R.bSSRDenoised = false;

    if (!R.SSRSurf)
    {
        SSRTrace::Line("ssr: left, no SSRSurf");
        return;
    }

    IDirect3DDevice9* pDevice = rage::grcDevice::GetD3DDevice();
    if (!pDevice)
        return;

    auto clearSSR = [&]()
    {
        IDirect3DSurface9* oldRT = nullptr;
        pDevice->GetRenderTarget(0, &oldRT);
        pDevice->SetRenderTarget(0, R.SSRSurf);
        pDevice->Clear(0, nullptr, D3DCLEAR_TARGET, D3DCOLOR_ARGB(0, 0, 0, 0), 1.0f, 0);
        if (oldRT)
        {
            pDevice->SetRenderTarget(0, oldRT);
            oldRT->Release();
        }
    };

    const bool ssrOn = R.SSREnabled();
    const bool rtOn = R.RTReflectionsEnabled() && R.bRTReflectionValid && R.RTReflectionTex &&
                      R.RTReflectionTex->mD3DTexture && FrameHistory::CanReproject(R.nRTReflectionFrame);
    if (R.ReducedRasterActive() || R.bSSRHistorySuspended)
    {
        // The lighting pass can bind the existing 1x1 transparent fallback
        // instead of clearing a full-size reflection target every frame.
        R.SSRResult = R.TransparentTex();
        if (!R.SSRResult) clearSSR();
        R.nSSRAccumFrame = 0;
        R.bSSRReprojValid = false;
        return;
    }
    if (!ssrOn && !rtOn)
    {
        SSRTrace::Line("ssr: left, off in the menu");
        clearSSR();
        R.nSSRAccumFrame = 0;
        return;
    }

    rage::grcViewport* vp = rage::GetCurrentViewport();
    if (vp)
        SSRTrace::Line("ssr: vp %p %dx%d near %.3f far %.1f", static_cast<void*>(vp), int(vp->mWidth), int(vp->mHeight), vp->mNearClip, vp->mFarClip);
    if (!R.SSREffect || !R.mDepthRT || !R.SSRHistoryTex || !vp || R.fSSRIntensity <= 0.0f ||
        !R.SSRTraceSurf[0] || !R.SSRFallbackSurf[0] || !R.SSRMarchDepthSurf)
    {
        SSRTrace::Line("ssr: left, effect %p depth %p history %p vp %p intensity %.2f trace %p fallback %p march depth %p",
            static_cast<void*>(R.SSREffect), static_cast<void*>(R.mDepthRT), static_cast<void*>(R.SSRHistoryTex),
            static_cast<void*>(vp), R.fSSRIntensity, static_cast<void*>(R.SSRTraceSurf[0]), static_cast<void*>(R.SSRFallbackSurf[0]),
            static_cast<void*>(R.SSRMarchDepthSurf));
        clearSSR();
        R.nSSRAccumFrame = 0;
        return;
    }

    // Put back in the reverse order as the function ends.
    SavedVertexInput savedVertexInput(pDevice);
    SavedTargets savedTargets(pDevice);

    pDevice->SetDepthStencilSurface(nullptr);
    pDevice->SetStreamSource(0, nullptr, 0, 0);
    pDevice->SetVertexDeclaration(nullptr);
    pDevice->SetFVF(kScreenVertexFVF);

    float width = float(RenderScale::ToRenderWidth(uint32_t(vp->mWidth)));
    float height = float(RenderScale::ToRenderHeight(uint32_t(vp->mHeight)));

    // Half: the march and the smoothing run on the half size targets, created as the full
    // size halved; the debug view stays full size.
    const bool half = ssrOn && R.SSRHalfRes() && R.SSRHalfSurf && R.SSRHalfDenoisedSurf && R.SSRTraceSurf[1] && R.SSRFallbackSurf[1];
    IDirect3DSurface9* ssrSurf = half ? R.SSRHalfSurf : R.SSRSurf;
    IDirect3DTexture9* ssrTex = half ? R.SSRHalfTex->mD3DTexture : R.SSRTex->mD3DTexture;
    IDirect3DSurface9* denoisedSurf = half ? R.SSRHalfDenoisedSurf : R.SSRDenoisedSurf;
    IDirect3DTexture9* denoisedTex = half ? R.SSRHalfDenoisedTex->mD3DTexture
                                          : (R.SSRDenoisedTex ? R.SSRDenoisedTex->mD3DTexture : nullptr);

    auto& h = R.SSREffectHandles;
    ID3DXEffect* effect = R.SSREffect;
    D3DMATRIX proj = *(D3DMATRIX*)vp->mProjectionMatrix;

    ScreenQuad screenQuad = {};
    // Viewport, quad and the effect's pixel size and reconstruction basis for a w x h target.
    auto setPassSize = [&](float w, float hgt)
    {
        D3DVIEWPORT9 vpDesc = {};
        vpDesc.MaxZ = 1.0f;
        vpDesc.Width = DWORD(w);
        vpDesc.Height = DWORD(hgt);
        pDevice->SetViewport(&vpDesc);

        screenQuad = ScreenQuad::Full(w, hgt);
        SetTargetSize(effect, h, proj, w, hgt);
    };
    setPassSize(half ? float(DWORD(width) / 2) : width, half ? float(DWORD(height) / 2) : height);

    effect->SetTexture(h.DepthTex2D, LightingDepth());
    effect->SetTexture(h.HistoryTex2D, R.SSRHistoryTex->mD3DTexture);
    BindMotionVectors(effect, FrameHistory::CanReproject(R.nSSRHistoryFrame));
    // Last frame's fog pass copied this depth along with the history; this frame's has not
    // run yet.
    const bool prevDepth = R.PreAlphaDepthCopyRT && R.PreAlphaDepthCopyRT->mD3DTexture;
    effect->SetTexture(h.PrevDepthTex2D, prevDepth ? R.PreAlphaDepthCopyRT->mD3DTexture : nullptr);
    effect->SetFloat(h.fUsePrevDepth, prevDepth ? 1.0f : 0.0f);
    SetPrevDepthRange(effect, h);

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
    effect->SetFloat(h.fMarchFullDepth, R.SSRMarchFullDepth() ? 1.0f : 0.0f);
    const bool temporal = ssrOn && R.fSSRTemporalBlend > 0.0f && h.techSSRTemporal && R.SSRAccumSurf[half][0] && R.SSRAccumSurf[half][1] &&
                          R.SSRHitDistSurf[half];
    SetNoiseOffset(effect, temporal && R.bSSRTemporalJitter);
    effect->SetFloat(h.fTowardCamera, R.fSSRTowardCamera);
    effect->SetFloat(h.fReflectionBlur, R.fSSRReflectionBlur);
    effect->SetFloat(h.fDistanceFade, R.fSSRDistanceFade);
    effect->SetFloat(h.fFallback, ssrOn ? R.fSSRFallback : 0.0f);
    effect->SetFloat(h.fNeighbourFill, ssrOn ? R.fSSRNeighbourFill : 0.0f);
    // The fill's distance gate reads how far the hits went, which the march writes with its second target
    const bool hitDistances = R.SSRHitDistSurf[half] && R.SSRHitDistTex[half] && R.fSSRNeighbourFillMinDistance > 0.0f;
    effect->SetFloat(h.fFillMinDistance, hitDistances ? R.fSSRNeighbourFillMinDistance / (std::max)(R.fSSRMaxDistance, 0.01f) : 0.0f);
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
                           R.RayCloudTex && R.nRayCloudFrame == R.nRTReflectionFrame;
    effect->SetTexture(h.RayCloudTex2D, rayClouds ? R.RayCloudTex : nullptr);
    if (h.fineReflections) effect->SetFloat(h.fineReflections, R.fineReflections ? 1.f : 0.f);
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
    SavedShaderConstants savedConstants(pDevice);
    AppliedRenderStates renderStates(pDevice, kSSRRenderStates);
    AppliedSamplerStates samplerStates(pDevice);
    {
        SetTextureBoth(pDevice, 3, nullptr);

        // D3DX saving the state it changes, through state blocks, left the smoothing and the
        // accumulation in play drawing with what the game had bound: the textures they set
        // did not take. This function saves and puts back what the passes touch itself.
        effect->SetTechnique(h.techSSR);
        effect->Begin(&passes, D3DXFX_DONOTSAVESTATE);
    }
    {
        // The march, the guess for its misses (skipped while SSRFallback is
        // 0, SSR_PS then does not read it), and the two together. Each draws every pixel of
        // the viewport, no blending, nothing discarded: nothing is cleared first.
        auto draw = [&](UINT pass, IDirect3DSurface9* target)
        {
            const HRESULT rtHr = pDevice->SetRenderTarget(0, target);
            const HRESULT passHr = effect->BeginPass(pass);
            const HRESULT commitHr = effect->CommitChanges();
            BindEffectSamplers(pDevice, effect);
            SSRTrace::State(pDevice, "ssr pass");
            const HRESULT drawHr = screenQuad.Draw(pDevice);
            const HRESULT endHr = effect->EndPass();
            if (SSRTrace::Active())
            {
                D3DVIEWPORT9 view = {};
                pDevice->GetViewport(&view);
                SSRTrace::Line("ssr: pass %u of %u into %p (%ux%u view) rt %08x pass %08x draw %08x",
                    pass, passes, static_cast<void*>(target), unsigned(view.Width), unsigned(view.Height),
                    unsigned(rtHr), unsigned(passHr), unsigned(drawHr));
            }
            return SUCCEEDED(rtHr) && SUCCEEDED(passHr) && SUCCEEDED(commitHr) && SUCCEEDED(drawHr) && SUCCEEDED(endHr);
        };
        // The depth the march steps through, at half the full size whatever size SSR runs at;
        // timed with the march. Skipped in DXR-only mode (SSR off, RayTracedReflections on).
        if (ssrOn)
        {
            ProfilerMark(pDevice, kProfSSRTrace, true);
            setPassSize(float(DWORD(width) / 2), float(DWORD(height) / 2));
            const bool depthOk = draw(4, R.SSRMarchDepthSurf);
            setPassSize(half ? float(DWORD(width) / 2) : width, half ? float(DWORD(height) / 2) : height);
            effect->SetTexture(h.MarchDepthTex2D, R.SSRMarchDepthTex->mD3DTexture);

            // Before denoising, its target is free for short paint-to-window rays.
            // A missing replay, camera cut or resize must not reuse stale hits.
            bool glass = false;
            if (passes > 5 && RenderSkip::glassReplays && vehicleUnits && R.bGlassReflections && R.vehicleGlassTex &&
                denoisedSurf && denoisedTex && R.vehicleGlassFrame == R.nSSRHistoryFrame &&
                FrameHistory::CanReproject(R.vehicleGlassFrame))
            {
                const bool accumulateGlass = temporal && R.bSSRAccumHalf == half &&
                    FrameHistory::CanReproject(R.nSSRAccumFrame);
                effect->SetFloat(h.fTemporalBlend, accumulateGlass ? R.fSSRTemporalBlend : 0.0f);
                effect->SetTexture(h.vehicleGlassTex, R.vehicleGlassTex);
                glass = draw(5, denoisedSurf);
            }
            effect->SetTexture(h.vehicleGlassTex, glass ? denoisedTex : nullptr);
            effect->SetFloat(h.useVehicleGlass, glass ? 1.f : 0.f);

            // The march also writes how far its rays went, for the accumulation and the fill's distance gate.
            IDirect3DSurface9* oldTarget1 = nullptr;
            if (temporal || hitDistances)
            {
                pDevice->GetRenderTarget(1, &oldTarget1);
                pDevice->SetRenderTarget(1, R.SSRHitDistSurf[half]);
            }
            const bool traceOk = draw(0, R.SSRTraceSurf[half]);
            effect->SetTexture(h.vehicleGlassTex, nullptr);
            ProfilerMark(pDevice, kProfSSRTrace, false);
            if (temporal || hitDistances)
            {
                pDevice->SetRenderTarget(1, oldTarget1);
                SAFE_RELEASE(oldTarget1);
            }
            if (depthOk && traceOk && rtOn && R.SSRTraceTex[1] && R.SSRTraceTex[1]->mD3DTexture)
            {
                R.bSSRTraceHalfValid = half || (R.SSRTraceSurf[0] && R.SSRTraceSurf[1] &&
                    SUCCEEDED(pDevice->StretchRect(R.SSRTraceSurf[0], nullptr, R.SSRTraceSurf[1], nullptr, D3DTEXF_LINEAR)));
            }
        }
        else
        {
            pDevice->SetRenderTarget(0, R.SSRTraceSurf[half]);
            pDevice->Clear(0, nullptr, D3DCLEAR_TARGET, D3DCOLOR_ARGB(0, 0, 0, 0), 1.0f, 0);
        }
        if (hitDistances)
            effect->SetTexture(h.SSRHitDistTex2D, R.SSRHitDistTex[half]->mD3DTexture);
        effect->SetTexture(h.SSRResultTex2D, R.SSRTraceTex[half]->mD3DTexture);
        IDirect3DTexture9* fill = R.SSRFallbackTex[half]->mD3DTexture;
        ProfilerMark(pDevice, kProfSSRFill, true);
        if (ssrOn && (R.fSSRFallback > 0.0f || R.fSSRNeighbourFill > 0.0f))
        {
            draw(1, R.SSRFallbackSurf[half]);
            // The fill's cascade, each step twice as far out as the last (the first reached nine
            // pixels), taking turns between the two targets; in pixels of this size.
            if (R.SSRSpreadSurf[half] && R.fSSRNeighbourFill > 0.0f)
            {
                IDirect3DSurface9* surfs[2] = { R.SSRSpreadSurf[half], R.SSRFallbackSurf[half] };
                IDirect3DTexture9* texs[2] = { R.SSRSpreadTex[half]->mD3DTexture, R.SSRFallbackTex[half]->mD3DTexture };
                for (int step = 0; step < 2; ++step)
                {
                    effect->SetTexture(h.SSRFallbackTex2D, fill);
                    effect->SetFloat(h.fSpreadRadius, step ? 36.0f : 18.0f);
                    draw(2, surfs[step]);
                    fill = texs[step];
                }
            }
        }
        ProfilerMark(pDevice, kProfSSRFill, false);
        effect->SetTexture(h.SSRFallbackTex2D, fill);
        ProfilerMark(pDevice, kProfSSRResolve, true);
        draw(3, ssrSurf);
        ProfilerMark(pDevice, kProfSSRResolve, false);
    }
    effect->End();
    effect->SetTexture(h.WetMaskTex2D, nullptr);
    effect->SetTexture(h.RayCloudTex2D, nullptr);

    // Debug view, while the G-buffer still holds this frame. Changes nothing the game sees.
    // Smooth the result into the texture deferred_lighting reads (skipped in DXR-only mode: helper already denoised & resolved).
    R.bSSRDenoised = false;
    if (ssrOn && R.fSSRDenoiseRadius > 0.0f && denoisedSurf && denoisedTex && h.techSSRDenoise)
    {
        effect->SetTexture(h.SSRResultTex2D, ssrTex);
        // The radius is in full size pixels, so the blur covers the same part of the screen.
        effect->SetFloat(h.fDenoiseRadius, half ? R.fSSRDenoiseRadius * 0.5f : R.fSSRDenoiseRadius);
        // The fallback texture is no longer needed after resolve. Reuse its
        // point sampler for SSR confidence even when hit distances are off.
        if (rtOn) effect->SetTexture(h.SSRFallbackTex2D, R.SSRTraceTex[half]->mD3DTexture);
        effect->SetFloat(h.fDenoiseSSROnly, rtOn ? 2.0f : 1.0f);
        pDevice->SetRenderTarget(0, denoisedSurf);
        effect->SetTechnique(h.techSSRDenoise);
        const HRESULT beginHr = effect->Begin(&passes, D3DXFX_DONOTSAVESTATE);
        const HRESULT passHr = effect->BeginPass(0);
        effect->CommitChanges();
        BindEffectSamplers(pDevice, effect);
        SSRTrace::State(pDevice, "ssr denoise");
        SSRTrace::Contents(pDevice, "denoise input", ssrTex);
        ProfilerMark(pDevice, kProfSSRDenoise, true);
        const HRESULT drawHr = screenQuad.Draw(pDevice);
        ProfilerMark(pDevice, kProfSSRDenoise, false);
        effect->EndPass();
        effect->End();
        if (rtOn) effect->SetTexture(h.SSRFallbackTex2D, nullptr);
        SSRTrace::Line("ssr denoise: begin %08x pass %08x draw %08x passes %u", unsigned(beginHr), unsigned(passHr), unsigned(drawHr), passes);
        SSRTrace::Contents(pDevice, "denoise output", denoisedTex);
        R.bSSRDenoised = true;
    }
    IDirect3DTexture9* ssrResult = R.bSSRDenoised ? denoisedTex : ssrTex;

    if (temporal)
    {
        const int sizeIndex = half ? 1 : 0;
        if (R.bSSRAccumHalf != half)
            R.nSSRAccumFrame = 0;
        R.bSSRAccumHalf = half;
        const int prev = R.nSSRAccumIndex, next = prev ^ 1;
        effect->SetTexture(h.SSRResultTex2D, ssrResult);
        effect->SetTexture(h.SSRAccumTex2D, R.SSRAccumTex[sizeIndex][prev]->mD3DTexture);
        effect->SetTexture(h.SSRHitDistTex2D, R.SSRHitDistTex[sizeIndex]->mD3DTexture);
        const bool history = FrameHistory::CanReproject(R.nSSRAccumFrame);
        BindMotionVectors(effect, history);
        effect->SetFloat(h.fTemporalBlend, history ? R.fSSRTemporalBlend : 0.0f);
        effect->SetFloat(h.fTemporalAnySurface, 0.0f);
        if (SSRTrace::Active())
        {
            SSRTrace::Line("ssr temporal: input %s, history %s of scene %u, reprojects %d, motion %p, into %s",
                SSRTrace::TextureName(ssrResult).c_str(), SSRTrace::TextureName(R.SSRAccumTex[sizeIndex][prev]->mD3DTexture).c_str(),
                unsigned(R.nSSRAccumFrame), int(history), static_cast<void*>(history ? FrameHistory::MotionVectors() : nullptr),
                SSRTrace::TextureName(R.SSRAccumTex[sizeIndex][next]->mD3DTexture).c_str());
            SSRTrace::Contents(pDevice, "temporal input", ssrResult);
            SSRTrace::Contents(pDevice, "temporal history", R.SSRAccumTex[sizeIndex][prev]->mD3DTexture);
        }
        pDevice->SetRenderTarget(0, R.SSRAccumSurf[sizeIndex][next]);
        effect->SetTechnique(h.techSSRTemporal);
        effect->Begin(&passes, D3DXFX_DONOTSAVESTATE);
        effect->BeginPass(0);
        effect->CommitChanges();
        BindEffectSamplers(pDevice, effect);
        SSRTrace::State(pDevice, "ssr temporal");
        ProfilerMark(pDevice, kProfSSRTemporal, true);
        screenQuad.Draw(pDevice);
        ProfilerMark(pDevice, kProfSSRTemporal, false);
        effect->EndPass();
        effect->End();
        ssrResult = R.SSRAccumTex[sizeIndex][next]->mD3DTexture;
        R.nSSRAccumIndex = next;
        R.nSSRAccumFrame = FrameHistory::Frame();
    }
    else
        R.nSSRAccumFrame = 0;
    R.SSRResult = ssrResult;
    if (SSRTrace::Active())
    {
        SSRTrace::Line("ssr: done, half %d denoised %d temporal %d result %s, history this frame %d",
            int(half), int(R.bSSRDenoised), int(temporal), SSRTrace::TextureName(ssrResult).c_str(), int(R.bSSRHistoryThisFrame));
        SSRTrace::Contents(pDevice, "trace", R.SSRTraceTex[half] ? R.SSRTraceTex[half]->mD3DTexture : nullptr);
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

        pDevice->SetRenderTarget(0, R.SSRDebugSurf);
        effect->SetTechnique(h.techSSRDebug);
        effect->Begin(&passes, D3DXFX_DONOTSAVESTATE);
        effect->BeginPass(0);
        effect->CommitChanges();
        BindEffectSamplers(pDevice, effect);
        ProfilerScope timed(pDevice, kProfSSRDebug);
        screenQuad.Draw(pDevice);
        effect->EndPass();
        effect->End();
        R.bSSRDebugValid = true;
    }

    // Camera for the car glass shaders, which draw after lighting.
    if (R.bGlassReflections)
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
    SavedShaderConstants savedConstants(pDevice);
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
    effect->SetTexture(h.DebugTex2D, R.SSRDebugTex->mD3DTexture);
    UINT passes = 0;
    effect->SetTechnique(h.techSSRDebugCopy);
    effect->Begin(&passes, 0);
    effect->BeginPass(0);
    effect->CommitChanges();
    BindEffectSamplers(pDevice, effect);
    screenQuad.Draw(pDevice);
    effect->EndPass();
    effect->End();

    SAFE_RELEASE(rt0);
}
