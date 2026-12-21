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

export module ambientocclusion;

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

// Ambient occlusion (AO.fx) into the G-buffer before deferred lighting.

// AO's targets all exist. Loading a game from the menu once drew a frame after OnDeviceLost released them and before
// OnDeviceReset made them again, and crashed on AOCamDepthTex
static bool AOTargetsReady()
{
    auto& R = PostFxResources;
    bool ready = R.mSpecularRT && R.mSpecularRT->mD3DTexture && R.AOCamDepthTex &&
                 R.AOCamDepthTex->mD3DTexture && R.AOTex && R.AOTex->mD3DTexture && R.AOBlurTex && R.AOBlurTex->mD3DTexture &&
                 R.AOSurf && R.AOBlurSurf;
    ready = ready && !R.AOCamDepthSurf.empty() &&
            std::all_of(R.AOCamDepthSurf.begin(), R.AOCamDepthSurf.end(), [](auto* surface) { return surface != nullptr; });
    static bool wasReady = true;
    if (ready != wasReady)
    {
        wasReady = ready;
        FusionLog::Write("PostFx", "AO", ready ? "targets back, AO drawn again"
                                               : "a target is missing (cam depth %p, ao %p, blur %p, specular %p), thread %lu: AO skipped",
                         (void*)R.AOCamDepthTex, (void*)R.AOTex, (void*)R.AOBlurTex, (void*)R.mSpecularRT, GetCurrentThreadId());
    }
    return ready;
}

// All draws here are inside one effect. Mips and bilateral passes each
// keep their shader bound across the entire series.
static bool DrawOcclusion(IDirect3DDevice9* device, rage::grcViewport* viewport, IDirect3DSurface9* specular,
                          IDirect3DTexture9* depth, bool gtao, bool history)
{
    auto& R = PostFxResources;
    auto& h = R.AOEffectHandles;
    auto* effect = R.AOEffect;
    const auto& proj = *reinterpret_cast<const D3DMATRIX*>(viewport->mProjectionMatrix);
    const auto width = RenderScale::ToRenderWidth(uint32_t(viewport->mWidth));
    const auto height = RenderScale::ToRenderHeight(uint32_t(viewport->mHeight));
    D3DSURFACE_DESC aoDesc{};
    if (!width || !height || FAILED(R.AOSurf->GetDesc(&aoDesc)) || !aoDesc.Width || !aoDesc.Height)
        return false;
    const bool half = aoDesc.Width < width || aoDesc.Height < height;
    const float aoWidth = float(aoDesc.Width), aoHeight = float(aoDesc.Height);
    const auto screenQuad = ScreenQuad::Full(float(width), float(height));
    const auto aoQuad = ScreenQuad::Full(aoWidth, aoHeight);
    const float aoTexel[] = { 1.0f / aoWidth, 1.0f / aoHeight };
    auto* ao = R.AOTex->mD3DTexture;
    const bool temporal = gtao && R.fAmbientOcclusionTemporal > 0.0f && R.AOAccumSurf[0] && R.AOAccumSurf[1];

    effect->SetTexture(h.DepthTex2D, depth);
    SetDepthRange(effect, h, viewport->mNearClip, viewport->mFarClip);
    {
        ProfilerScope timed(device, kProfAODepth);
        if (FAILED(device->SetRenderTarget(0, R.AOCamDepthSurf[0])) || !DrawBoundEffectPass(device, effect, 0, screenQuad))
            return false;
        effect->SetTexture(h.AOCamDepthTexture2D, R.AOCamDepthTex->mD3DTexture);

        // GTAO caps the projected radius at a quarter screen height and
        // samples at least step+1 pixels away. Never build unreachable mips.
        size_t levels = R.AOCamDepthSurf.size();
        if (gtao)
        {
            const float maxOffset = (std::max)(16.0f, aoHeight * 0.25f);
            const int last = int(std::floor(std::log2(maxOffset))) - R.nAmbientOcclusionLogMaxOffset;
            levels = (std::min)(levels, size_t(1 + (std::max)(last, 0)));
        }
        if (levels > 1)
        {
            if (FAILED(effect->BeginPass(1))) return false;
            bool ok = true;
            auto mipWidth = width, mipHeight = height;
            for (size_t i = 1; ok && i < levels; ++i)
            {
                const float dimensions[] = { float(mipWidth), float(mipHeight) };
                const float texel[] = { 1.0f / mipWidth, 1.0f / mipHeight };
                effect->SetFloatArray(h.vec2PrevMipSize, dimensions, 2);
                effect->SetFloatArray(h.vec2PrevMipTexel, texel, 2);
                effect->SetInt(h.iPreviousMip, int(i - 1));
                mipWidth = (std::max)(1u, mipWidth / 2);
                mipHeight = (std::max)(1u, mipHeight / 2);
                ok = SUCCEEDED(device->SetRenderTarget(0, R.AOCamDepthSurf[i])) &&
                     DrawEffectQuad(device, effect, ScreenQuad::Full(float(mipWidth), float(mipHeight)));
            }
            if (FAILED(effect->EndPass()) || !ok) return false;
        }
    }

    SetTargetSize(effect, h, proj, aoWidth, aoHeight);
    effect->SetFloat(h.fRadius, R.fAmbientOcclusionRadius);
    effect->SetFloat(h.fProjScale, proj._22 * 0.5f * aoHeight);
    if (gtao)
    {
        auto* normals = R.mNormalRT ? R.mNormalRT->mD3DTexture : nullptr;
        effect->SetTexture(h.NormalTex2D, normals);
        effect->SetFloat(h.fUseNormals, normals ? 1.0f : 0.0f);
        D3DXVECTOR4 toView[3];
        WorldToViewRows(viewport, toView);
        effect->SetVectorArray(h.vec4WorldToView, toView, 3);
        effect->SetFloat(h.fGTAOStrength, R.fAmbientOcclusionGTAOStrength);
        effect->SetFloat(h.fThinOccluders, R.fAmbientOcclusionGTAOThinOccluders);
        auto offset = temporal ? FrameHistory::NoiseOffset() : std::array<float, 2>{};
        effect->SetFloatArray(h.vec2NoiseOffset, offset.data(), 2);
    }
    else
    {
        effect->SetFloat(h.fBias, R.fAmbientOcclusionBias);
        effect->SetFloat(h.fIntensity, R.fAmbientOcclusionIntensity);
    }

    // The march clips distant pixels. Leave those fully visible.
    if (FAILED(device->SetRenderTarget(0, R.AOSurf)) ||
        FAILED(device->Clear(0, nullptr, D3DCLEAR_TARGET, D3DCOLOR_ARGB(255, 255, 255, 255), 1.0f, 0)) ||
        !DrawBoundEffectPass(device, effect, gtao ? 5 : 2, aoQuad, kProfAOMain))
        return false;

    IDirect3DTexture9* result = ao;
    if (temporal)
    {
        const int prev = R.nAOAccumIndex, next = prev ^ 1;
        if (history)
        {
            D3DXVECTOR4 rows[4];
            ViewToClipRows(viewport, FrameHistory::Previous().ViewProjection, rows);
            effect->SetVectorArray(h.vec4ViewToPrevClip, rows, 4);
        }
        BindHistoryDepth(effect, h);
        BindMotionVectors(effect, h, history);
        effect->SetFloat(h.fTemporalBlend, history ? R.fAmbientOcclusionTemporal : 0.0f);
        effect->SetTexture(h.AOTexture2D, ao);
        effect->SetTexture(h.AOHistoryTex2D, R.AOAccumTex[prev]->mD3DTexture);
        if (SUCCEEDED(device->SetRenderTarget(0, R.AOAccumSurf[next])) &&
            DrawBoundEffectPass(device, effect, 6, aoQuad, kProfAOTemporal))
        {
            R.nAOAccumIndex = next;
            R.nAOAccumFrame = FrameHistory::Frame();
            result = R.AOAccumTex[next]->mD3DTexture;
        }
    }

    if (R.nAmbientOcclusionBlurPasses > 0 && R.fAmbientOcclusionBlurRadius > 0.0f)
    {
        ProfilerScope timed(device, kProfAOBlur);
        if (FAILED(effect->BeginPass(3))) return false;
        auto blur = [&](IDirect3DSurface9* target, IDirect3DTexture9* input, float x, float y)
        {
            const float direction[] = { x, y };
            effect->SetTexture(h.AOTexture2D, input);
            effect->SetFloatArray(h.vec2BlurDirection, direction, 2);
            return SUCCEEDED(device->SetRenderTarget(0, target)) && DrawEffectQuad(device, effect, aoQuad);
        };
        bool ok = true;
        for (int i = 0; ok && i < R.nAmbientOcclusionBlurPasses; ++i)
        {
            ok = blur(R.AOBlurSurf, result, aoTexel[0] * R.fAmbientOcclusionBlurRadius, 0.0f) &&
                 blur(R.AOSurf, R.AOBlurTex->mD3DTexture, 0.0f, aoTexel[1] * R.fAmbientOcclusionBlurRadius);
            result = ao;
        }
        if (FAILED(effect->EndPass()) || !ok) return false;
    }

    auto* albedo = gtao && R.bAmbientOcclusionMultiBounce && R.mDiffuseRT ? R.mDiffuseRT->mD3DTexture : nullptr;
    effect->SetTexture(h.AlbedoTex2D, albedo);
    effect->SetFloat(h.fMultiBounce, albedo ? 1.0f : 0.0f);
    effect->SetTexture(h.AOTexture2D, result);
    effect->SetFloatArray(h.vec2AOTexelSize, aoTexel, 2);
    effect->SetFloat(h.fUpsample, half ? 1.0f : 0.0f);
    return SUCCEEDED(device->SetRenderTarget(0, specular)) &&
           DrawBoundEffectPass(device, effect, 4, screenQuad, kProfAOApply);
}

export void RenderAmbientOcclusion()
{
    static auto setting = FusionFixSettings.GetRef("PREF_SAO");
    auto& R = PostFxResources;
    const auto mode = setting ? setting->get() : 0;
    const bool history = FrameHistory::CanReproject(R.nAOAccumFrame);
    R.nAOAccumFrame = R.nAOAppliedFrame = 0;
    if (!mode || !R.AOEffect || !R.AOEnabled || R.fAmbientOcclusionRadius <= 0.0f ||
        (mode != 2 && (!R.nAmbientOcclusionSamples || R.fAmbientOcclusionIntensity <= 0.0f)) ||
        R.HelperScreenEffect(R.ScreenOcclusion) || !AOTargetsReady())
        return;

    auto* device = rage::grcDevice::GetD3DDevice();
    auto* viewport = rage::GetCurrentViewport();
    auto* depth = LightingDepth();
    IDirect3DSurface9* specular = nullptr;
    if (!device || !viewport || !depth || FAILED(R.mSpecularRT->mD3DTexture->GetSurfaceLevel(0, &specular)))
        return;

    SavedSamplerRange<0, 8> savedSamplers(device);
    SavedFullscreenConstants savedConstants(device);
    SavedEffectPassStates savedStates(device);
    SavedShaders savedShaders(device);
    SavedVertexInput savedVertexInput(device);
    SavedTargets savedTargets(device);
    // The effect only sets the colour mask on its last pass. Start with
    // all channels enabled even if the previous draw wrote only alpha.
    static constexpr RenderStateValue states[] = {
        { D3DRS_SCISSORTESTENABLE, FALSE }, { D3DRS_SRGBWRITEENABLE, FALSE },
        { D3DRS_BLENDOP, D3DBLENDOP_ADD }, { D3DRS_COLORWRITEENABLE, 0xF }
    };
    AppliedRenderStates overrides(device, states);
    UINT passes = 0;
    if (savedSamplers.saved && savedConstants.saved && overrides && SUCCEEDED(device->SetDepthStencilSurface(nullptr)) &&
        SUCCEEDED(device->SetStreamSource(0, nullptr, 0, 0)) &&
        SUCCEEDED(device->SetVertexDeclaration(nullptr)) && SUCCEEDED(device->SetFVF(kScreenVertexFVF)) &&
        SUCCEEDED(R.AOEffect->Begin(&passes, D3DXFX_DONOTSAVESTATE)))
    {
        if (passes >= 7 && DrawOcclusion(device, viewport, specular, depth, mode == 2, history))
            R.nAOAppliedFrame = FrameHistory::Frame();
        R.AOEffect->End();
    }
    SAFE_RELEASE(specular);
}
