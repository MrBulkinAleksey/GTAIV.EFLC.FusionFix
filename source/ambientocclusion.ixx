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

using Layout = PostFxResource::OcclusionLayout;

static bool PrepareOcclusion(IDirect3DDevice9* device, bool gtao)
{
    auto& R = PostFxResources;
    Layout::Options use{ R.bAmbientOcclusionHalfRes, gtao,
        R.nAmbientOcclusionBlurPasses > 0 && R.fAmbientOcclusionBlurRadius > 0.0f,
        R.fAmbientOcclusionTemporal > 0.0f, R.wideOcclusion,
        R.nAmbientOcclusionMaxMipLevel, R.nAmbientOcclusionLogMaxOffset, R.nAmbientOcclusionGTAOSteps };
    auto prepare = [&] {
        return PrepareScreenTargets(device, R.aoWork, Layout::Plan(R.sceneWidth, R.sceneHeight, use));
    };
    if (prepare()) return true;
    // Some devices can't render into L8. Keep the depth chain on retry.
    if (use.wide || !R.aoWork.targets[Layout::Depth].surface) return false;
    R.wideOcclusion = use.wide = true;
    return prepare();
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
    auto& work = R.aoWork;
    const auto& cam = work.targets[Layout::Depth];
    const auto& raw = work.targets[Layout::Raw];
    const auto& filter = work.targets[Layout::Filter];
    const auto grid = work.layout.size[Layout::Raw];
    const auto width = R.sceneWidth, height = R.sceneHeight;
    const bool half = grid.width < width || grid.height < height;
    const float aoWidth = float(grid.width), aoHeight = float(grid.height);
    const auto screenQuad = ScreenQuad::Full(float(width), float(height));
    const auto aoQuad = ScreenQuad::Full(aoWidth, aoHeight);
    const float aoTexel[] = { 1.0f / aoWidth, 1.0f / aoHeight };
    const bool temporal = work.HasHistoryPair();

    effect->SetTexture(h.DepthTex2D, depth);
    SetDepthRange(effect, h, viewport->mNearClip, viewport->mFarClip);
    {
        ProfilerScope timed(device, kProfAODepth);
        if (FAILED(device->SetRenderTarget(0, cam.surface)) || !DrawBoundEffectPass(device, effect, 0, screenQuad))
            return false;
        effect->SetTexture(h.AOCamDepthTexture2D, cam.texture);

        if (!cam.mips.empty())
        {
            if (FAILED(effect->BeginPass(1))) return false;
            bool ok = true;
            auto mipWidth = width, mipHeight = height;
            for (size_t i = 0; ok && i < cam.mips.size(); ++i)
            {
                const float dimensions[] = { float(mipWidth), float(mipHeight) };
                const float texel[] = { 1.0f / mipWidth, 1.0f / mipHeight };
                effect->SetFloatArray(h.vec2PrevMipSize, dimensions, 2);
                effect->SetFloatArray(h.vec2PrevMipTexel, texel, 2);
                effect->SetInt(h.iPreviousMip, int(i));
                mipWidth = (std::max)(1u, mipWidth / 2);
                mipHeight = (std::max)(1u, mipHeight / 2);
                ok = SUCCEEDED(device->SetRenderTarget(0, cam.mips[i])) &&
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
    // On a cut the temporal shader would only copy the march. Seed the
    // FP16 history directly, before any spatial filtering.
    const int prev = work.historyIndex, next = prev ^ 1;
    const bool seed = temporal && !history;
    const auto& marchTarget = seed ? work.History(next) : raw;
    if (FAILED(device->SetRenderTarget(0, marchTarget.surface)) ||
        FAILED(device->Clear(0, nullptr, D3DCLEAR_TARGET, D3DCOLOR_ARGB(255, 255, 255, 255), 1.0f, 0)) ||
        !DrawBoundEffectPass(device, effect, gtao ? 5 : 2, aoQuad, kProfAOMain))
        return false;

    auto* result = marchTarget.texture;
    if (temporal && history)
    {
        D3DXVECTOR4 rows[4];
        ViewToClipRows(viewport, FrameHistory::Previous().ViewProjection, rows);
        effect->SetVectorArray(h.vec4ViewToPrevClip, rows, 4);
        BindHistoryDepth(effect, h);
        BindMotionVectors(effect, h, true);
        effect->SetFloat(h.fTemporalBlend, R.fAmbientOcclusionTemporal);
        effect->SetTexture(h.AOTexture2D, result);
        effect->SetTexture(h.AOHistoryTex2D, work.History(prev).texture);
        if (SUCCEEDED(device->SetRenderTarget(0, work.History(next).surface)) &&
            DrawBoundEffectPass(device, effect, 6, aoQuad, kProfAOTemporal))
            result = work.History(next).texture;
    }
    if (temporal && result == work.History(next).texture)
    {
        work.historyIndex = next;
        work.historyFrame = FrameHistory::Frame();
    }

    if (filter.surface)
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
            ok = blur(filter.surface, result, aoTexel[0] * R.fAmbientOcclusionBlurRadius, 0.0f) &&
                 blur(raw.surface, filter.texture, 0.0f, aoTexel[1] * R.fAmbientOcclusionBlurRadius);
            result = raw.texture;
        }
        if (FAILED(effect->EndPass()) || !ok) return false;
    }

    auto* albedo = gtao && R.bAmbientOcclusionMultiBounce && R.mDiffuseRT ? R.mDiffuseRT->mD3DTexture : nullptr;
    effect->SetTexture(h.AlbedoTex2D, albedo);
    effect->SetFloat(h.fMultiBounce, albedo ? 1.0f : 0.0f);
    effect->SetTexture(h.AOTexture2D, result);
    effect->SetFloatArray(h.vec2AOTexelSize, aoTexel, 2);
    effect->SetFloat(h.fUpsample, half ? 1.0f : 0.0f);
    // OutputAO returns zero RGB and opacity 1 - visibility. Only the
    // stored blue channel is multiplied by the remaining visibility.
    static constexpr RenderStateValue applyStates[] = {
        { D3DRS_ALPHABLENDENABLE, TRUE }, { D3DRS_BLENDOP, D3DBLENDOP_ADD },
        { D3DRS_SRCBLEND, D3DBLEND_ZERO }, { D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA },
        { D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_BLUE }
    };
    AppliedRenderStates blend(RealDevice(device), applyStates);
    return blend && SUCCEEDED(device->SetRenderTarget(0, specular)) &&
           DrawBoundEffectPass(device, effect, 4, screenQuad, kProfAOApply);
}

export void RenderAmbientOcclusion()
{
    static auto setting = FusionFixSettings.GetRef("PREF_SAO");
    auto& R = PostFxResources;
    const auto mode = setting ? setting->get() : 0;
    auto& work = R.aoWork;
    R.nAOAppliedFrame = 0;
    if (!mode || !R.AOEffect || R.fAmbientOcclusionRadius <= 0.0f ||
        (mode == 2 && R.fAmbientOcclusionGTAOStrength <= 0.0f) ||
        (mode != 2 && (!R.nAmbientOcclusionSamples || R.fAmbientOcclusionIntensity <= 0.0f)))
    {
        PrepareScreenTargets(nullptr, work, Layout{});
        return;
    }

    // Loading a save can draw a frame between device loss and reset.
    if (R.HelperScreenEffect(R.ScreenOcclusion) || !R.mSpecularRT || !R.mSpecularRT->mD3DTexture)
    {
        work.historyFrame = 0;
        return;
    }
    auto* device = rage::grcDevice::GetD3DDevice();
    auto* viewport = rage::GetCurrentViewport();
    auto* depth = LightingDepth();
    if (!device || !MatchesSceneGrid(viewport) || !depth || !PrepareOcclusion(device, mode == 2))
    {
        work.historyFrame = 0;
        return;
    }
    const bool history = FrameHistory::CanReproject(work.historyFrame);
    work.historyFrame = 0;
    IDirect3DSurface9* specular = nullptr;
    if (FAILED(R.mSpecularRT->mD3DTexture->GetSurfaceLevel(0, &specular)) || !specular)
        return;

    ScreenSpacePass state(device, kSSRRenderStates, 0xffu);
    UINT passes = 0;
    if (state && SUCCEEDED(R.AOEffect->Begin(&passes, D3DXFX_DONOTSAVESTATE)))
    {
        const bool applied = passes >= 7 && DrawOcclusion(device, viewport, specular, depth, mode == 2, history);
        if (SUCCEEDED(R.AOEffect->End()) && applied)
            R.nAOAppliedFrame = FrameHistory::Frame();
        else
            work.historyFrame = 0;
    }
    SAFE_RELEASE(specular);
}
