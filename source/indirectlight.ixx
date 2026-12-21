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

export module indirectlight;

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

// Screen space indirect light (SSGI) for deferred lighting.

using Layout = PostFxResource::LightingLayout;

// Before deferred lighting, after contact shadows: indirect light at half resolution,
// smoothed and accumulated, into GIResult for deferred_lighting. It reads the scene the fog
// pass copied last frame, with the camera of last frame (FrameHistory).
// A pass into two targets of one size: colour writes on for the second, which the game may have left off.
static bool DrawEffectPassTwo(IDirect3DDevice9* pDevice, ID3DXEffect* effect, D3DXHANDLE technique, IDirect3DSurface9* target0,
                              IDirect3DSurface9* target1, float width, float height, int profile)
{
    SecondTarget second(pDevice, target1);
    return second && DrawEffectPass(pDevice, effect, technique, target0, width, height, profile);
}

// FusedLightingPasses: indirect light from its march and the contact shadows left waiting
// (ContactPending), both at half size (width, height), smoothed, accumulated and brought up to full size by three
// passes for both (GIContact*_PS in SSR.fx), into GIResult and ContactResult. The effect holds the march's depth,
// target size, last frame's depth and the reprojection to last frame, which both take.
static bool RenderFused(IDirect3DDevice9* pDevice, ID3DXEffect* effect, const D3DMATRIX& proj, float width, float height,
                        float fullWidth, float fullHeight)
{
    auto& R = PostFxResources;
    auto& h = R.SSREffectHandles;
    auto& gi = R.giWork;
    auto& shadows = R.contactWork;
    IDirect3DTexture9* contact = R.ContactPending;
    const bool contactHistory = R.bContactPendingHistory;

    effect->SetTexture(h.SSRResultTex2D, gi.targets[Layout::Raw].texture);
    effect->SetTexture(h.ContactInTex2D, contact);
    effect->SetFloat(h.fDenoiseRadius, R.fSSRDenoiseRadius * 0.5f);
    if (!DrawEffectPassTwo(pDevice, effect, h.techGIContactDenoise, gi.targets[Layout::Filter].surface, shadows.targets[Layout::Filter].surface, width, height, kProfGIDenoise))
        return false;

    const int prev = gi.historyIndex, next = prev ^ 1;
    const int contactPrev = shadows.historyIndex, contactNext = contactPrev ^ 1;
    const bool history = FrameHistory::CanReproject(gi.historyFrame);
    effect->SetTexture(h.SSRResultTex2D, gi.targets[Layout::Filter].texture);
    effect->SetTexture(h.ContactInTex2D, shadows.targets[Layout::Filter].texture);
    effect->SetTexture(h.SSRAccumTex2D, gi.History(prev).texture);
    effect->SetTexture(h.ContactHistTex2D, shadows.History(contactPrev).texture);
    BindMotionVectors(effect, history || contactHistory);
    effect->SetFloat(h.fTemporalBlend, history ? R.fGITemporalBlend : 0.0f);
    effect->SetFloat(h.fContactBlend, contactHistory ? R.fContactTemporalBlend : 0.0f);
    if (!DrawEffectPassTwo(pDevice, effect, h.techGIContactTemporal, gi.History(next).surface, shadows.History(contactNext).surface, width, height,
                      kProfGITemporal))
        return false;
    SetTargetSize(effect, h, proj, fullWidth, fullHeight);
    effect->SetTexture(h.SSRResultTex2D, gi.History(next).texture);
    effect->SetTexture(h.ContactInTex2D, shadows.History(contactNext).texture);
    if (!DrawEffectPassTwo(pDevice, effect, h.techGIContactUpsample, gi.targets[Layout::Full].surface, shadows.targets[Layout::Full].surface, fullWidth, fullHeight, kProfGIUpsample))
        return false;
    R.ContactPending = nullptr;
    gi.historyIndex = next;
    gi.historyFrame = FrameHistory::Frame();
    shadows.historyIndex = contactNext;
    shadows.historyFrame = FrameHistory::Frame();

    R.GIResult = gi.targets[Layout::Full].texture;
    R.nGIResultFrame = FrameHistory::Frame();
    R.ContactResult = shadows.targets[Layout::Full].texture;
    R.bContactValid = true;
    return true;
}

// Decide before the contact march whether GI can consume it. A helper
// frame or a missing scene history should leave contacts in their own pass.
export enum class IndirectPass { Skip, Separate, Fused };

export IndirectPass PrepareIndirectLight(IDirect3DDevice9* device)
{
    auto& R = PostFxResources;
    auto& gi = R.giWork;
    const auto& h = R.SSREffectHandles;
    auto skip = [&] {
        gi.historyFrame = R.nGIResultFrame = 0;
        R.GIResult = nullptr;
        return IndirectPass::Skip;
    };
    if (!R.SSGIEnabled() || R.fGIIntensity <= 0.0f || !R.SSREffect || !h.techSSGI)
    {
        if (gi.layout.size[Layout::Raw].width) PrepareScreenTargets(nullptr, gi, Layout{});
        return skip();
    }
    if (R.HelperScreenEffect(R.ScreenBounce) || !device || !MatchesSceneGrid(rage::GetCurrentViewport()) ||
        !LightingDepth() || !R.SSRHistoryTex || !R.SSRHistoryTex->mD3DTexture ||
        !FrameHistory::CanReproject(R.nSSRHistoryFrame))
        return skip();

    const bool debugHistory = R.SSRDebugMode() == R.kGIHistoryDebugMode && R.SSRDebugSurf && h.techSSRDebug;
    const auto plan = Layout::Plan(R.sceneWidth, R.sceneHeight, {
        .half = true,
        .smoothing = debugHistory || (R.fSSRDenoiseRadius > 0.0f && h.techSSRDenoise),
        .temporal = h.techSSRTemporal && (R.fGITemporalBlend > 0.0f || debugHistory || !h.techGIUpsample),
        .scalar = false
    });
    // The previous output may have been a filter or history fallback.
    if (gi.layout != plan)
    {
        R.GIResult = nullptr;
        R.nGIResultFrame = 0;
    }
    if (!PrepareScreenTargets(device, gi, plan)) return skip();
    const bool fuse = R.bFusedLightingPasses && !debugHistory && R.SSRDebugMode() != R.kContactDebugMode &&
        gi.targets[Layout::Filter].surface && gi.targets[Layout::Full].surface && gi.HasHistoryPair() &&
        R.fGITemporalBlend > 0.0f && h.techGIUpsample && h.techGIContactDenoise && h.techGIContactTemporal && h.techGIContactUpsample;
    return fuse ? IndirectPass::Fused : IndirectPass::Separate;
}

export void RenderIndirectLight(IDirect3DDevice9* pDevice)
{
    auto& R = PostFxResources;
    auto& gi = R.giWork;
    IDirect3DTexture9* prevGI = FrameHistory::CanReproject(R.nGIResultFrame) ? R.GIResult : nullptr;
    R.GIResult = nullptr;
    R.nGIResultFrame = 0;
    auto* vp = rage::GetCurrentViewport();
    auto* depth = LightingDepth();
    auto& h = R.SSREffectHandles;
    auto* effect = R.SSREffect;
    const auto& raw = gi.targets[Layout::Raw];
    const auto& filter = gi.targets[Layout::Filter];
    const auto& full = gi.targets[Layout::Full];
    if (!vp || !effect || !depth || !raw.surface || !R.SSRHistoryTex || !R.SSRHistoryTex->mD3DTexture)
    {
        gi.historyFrame = 0;
        return;
    }
    const bool debugHistory = R.SSRDebugMode() == R.kGIHistoryDebugMode && R.SSRDebugSurf && h.techSSRDebug;

    if (SSRTrace::Active())
    {
        const auto& cur = FrameHistory::Current();
        const auto& prv = FrameHistory::Previous();
        SSRTrace::Line("gi: vp near %.4f far %.1f; camera frame %u valid %d near %.4f far %.1f; previous frame %u valid %d near %.4f far %.1f; "
                       "cut %d; scene history of %u reprojects %d; accumulation of %u reprojects %d",
                       vp->mNearClip, vp->mFarClip, cur.Frame, int(cur.Valid), cur.Near, cur.Far, prv.Frame, int(prv.Valid), prv.Near, prv.Far,
                       int(FrameHistory::IsCameraCut()), R.nSSRHistoryFrame, int(FrameHistory::CanReproject(R.nSSRHistoryFrame)),
                       gi.historyFrame, int(FrameHistory::CanReproject(gi.historyFrame)));
        auto size = [](IDirect3DTexture9* texture) -> std::string
        {
            D3DSURFACE_DESC d = {};
            if (!texture || FAILED(texture->GetLevelDesc(0, &d)))
                return "none";
            return std::to_string(d.Width) + "x" + std::to_string(d.Height);
        };
        auto gameSize = [&](rage::grcRenderTargetPC* rt) { return size(rt ? rt->mD3DTexture : nullptr); };
        SSRTrace::Line("gi sizes: render scale active %d scale %.3f; game viewport %dx%d, screen %dx%d, ToRender %ux%u; depth %s, "
                       "depth copy %s, scene copy %s, history %s; GI raw %s denoised %s accum %s/%s full %s; SSR %s",
                       int(RenderScale::IsActive()), RenderScale::GetScale(), int(vp->mWidth), int(vp->mHeight),
                       rage::grcDevice::ms_nActiveWidth ? int(*rage::grcDevice::ms_nActiveWidth) : 0,
                       rage::grcDevice::ms_nActiveHeight ? int(*rage::grcDevice::ms_nActiveHeight) : 0,
                       RenderScale::ToRenderWidth(uint32_t(vp->mWidth)), RenderScale::ToRenderHeight(uint32_t(vp->mHeight)),
                       gameSize(R.mDepthRT).c_str(), gameSize(R.PreAlphaDepthCopyRT).c_str(), gameSize(R.FullScreenTex_temp1).c_str(),
                       gameSize(R.SSRHistoryTex).c_str(), size(raw.texture).c_str(), size(filter.texture).c_str(),
                       size(gi.History(0).texture).c_str(), size(gi.History(1).texture).c_str(), size(full.texture).c_str(), gameSize(R.SSRTex).c_str());
        SSRTrace::DepthProbe(pDevice, "gi depth", depth, vp->mNearClip, vp->mFarClip);
        SSRTrace::DepthProbe(pDevice, "gi previous depth", R.PreAlphaDepthCopyRT ? R.PreAlphaDepthCopyRT->mD3DTexture : nullptr,
                             prv.Near, prv.Far);
    }

    D3DXVECTOR4 reprojRows[4];
    ViewToClipRows(vp, FrameHistory::Previous().ViewProjection, reprojRows);

    const float fullWidth = float(R.sceneWidth), fullHeight = float(R.sceneHeight);
    const auto grid = gi.layout.size[Layout::Raw];
    const float width = float(grid.width), height = float(grid.height);
    const D3DMATRIX proj = *(D3DMATRIX*)vp->mProjectionMatrix;
    D3DXVECTOR4 toView[3];
    WorldToViewRows(vp, toView);
    SetTargetSize(effect, h, proj, width, height);

    const bool hasNormals = R.mNormalRT && R.mNormalRT->mD3DTexture;
    effect->SetTexture(h.DepthTex2D, depth);
    effect->SetTexture(h.HistoryTex2D, R.SSRHistoryTex->mD3DTexture);
    BindHistoryDepth(effect, h);
    BindMotionVectors(effect, true); // The scene history was validated above, independent of GI accumulation.
    if (hasNormals)
        effect->SetTexture(h.NormalTex2D, R.mNormalRT->mD3DTexture);
    effect->SetFloat(h.fUseGBufferNormals, (hasNormals && R.bSSRGBufferNormals) ? 1.0f : 0.0f);
    effect->SetVectorArray(h.vec4WaterToView, toView, 3);
    effect->SetVectorArray(h.vec4ViewToPrevClip, reprojRows, 4);
    SetDepthRange(effect, h, vp->mNearClip, vp->mFarClip);
    SetNoiseOffset(effect, gi.HasHistoryPair() && R.fGITemporalBlend > 0.0f);
    effect->SetFloat(h.fGIRayLength, R.fGIRayLength);
    effect->SetFloat(h.fGIThickness, R.fGIThickness);
    effect->SetFloat(h.fGIMaxViewDistance, R.fGIMaxDistance);
    effect->SetFloat(h.fGIIntensity, R.fGIIntensity);
    effect->SetFloat(h.fGIMaxBrightness, R.fGIMaxBrightness);
    effect->SetFloat(h.fGIOcclusion, R.fGIOcclusion);
    // Last frame's scene holds the surfaces' colour times the indirect light at fGIIntensity;
    // the rays take all but an intensity 1 share of it back out, see SSGI_PS.
    const bool feedback = R.fGIIntensity > 1.0f && R.mDiffuseRT && R.mDiffuseRT->mD3DTexture &&
                          prevGI && prevGI != raw.texture;
    effect->SetTexture(h.AlbedoLinearTex2D, feedback ? R.mDiffuseRT->mD3DTexture : nullptr);
    effect->SetTexture(h.GIPrevTex2D, feedback ? prevGI : nullptr);
    // The occlusion deferred_lighting already takes off the ambient, so SSGI_PS does not take it off again.
    const bool specular = R.mSpecularRT && R.mSpecularRT->mD3DTexture;
    effect->SetTexture(h.SpecularTex2D, specular ? R.mSpecularRT->mD3DTexture : nullptr);
    effect->SetFloat(h.fGIRespectAO, specular ? 1.0f : 0.0f);
    effect->SetFloat(h.fGIFeedback, feedback ? 1.0f - 1.0f / R.fGIIntensity : 0.0f);

    ScreenSpacePass pass(pDevice, kSSRRenderStates);
    if (!pass)
    {
        gi.historyFrame = 0;
        return;
    }

    if (!DrawEffectPass(pDevice, effect, h.techSSGI, raw.surface, width, height, kProfGIMarch))
    {
        gi.historyFrame = 0;
        return;
    }

    // FusedLightingPasses: the contact shadows left waiting (RenderContactShadows) go through the same three
    // passes, each for both into two targets
    if (R.ContactPending)
    {
        if (RenderFused(pDevice, effect, proj, width, height, fullWidth, fullHeight))
        {
            if (R.SSRDebugMode() == R.kGIDebugMode && R.SSRDebugSurf && h.techSSRDebug)
            {
                effect->SetTexture(h.SSRResultTex2D, R.GIResult);
                effect->SetFloat(h.fDebugMode, float(R.kGIDebugMode));
                R.bSSRDebugValid = DrawEffectPass(pDevice, effect, h.techSSRDebug, R.SSRDebugSurf, fullWidth, fullHeight);
            }
            return;
        }
        // Keep both previous histories and let FinishContactShadows retry separately.
        SetTargetSize(effect, h, proj, width, height);
    }

    // Filter all four channels, including the ambient share in alpha.
    IDirect3DTexture9* gathered = raw.texture;
    if (filter.surface && R.fSSRDenoiseRadius > 0.0f && h.techSSRDenoise)
    {
        effect->SetTexture(h.SSRResultTex2D, gathered);
        effect->SetFloat(h.fDenoiseRadius, R.fSSRDenoiseRadius * 0.5f);
        effect->SetFloat(h.fDenoiseSSROnly, 0.0f);
        if (DrawEffectPass(pDevice, effect, h.techSSRDenoise, filter.surface, width, height, kProfGIDenoise))
            gathered = filter.texture;
    }

    R.GIResult = gathered;
    R.nGIResultFrame = FrameHistory::Frame();
    IDirect3DTexture9* historyDebug = nullptr;
    // Without temporal blending the upsample already clears the sky.
    if (gi.HasHistoryPair())
    {
        const int prev = gi.historyIndex, next = prev ^ 1;
        effect->SetTexture(h.SSRResultTex2D, gathered);
        effect->SetTexture(h.SSRAccumTex2D, gi.History(prev).texture);
        const bool history = FrameHistory::CanReproject(gi.historyFrame);
        BindMotionVectors(effect, history);
        effect->SetFloat(h.fTemporalBlend, history ? R.fGITemporalBlend : 0.0f);
        effect->SetFloat(h.fTemporalAnySurface, 1.0f);
        // The SSR pass left the menu's debug view in fDebugMode; view 10 would turn this pass into its own.
        effect->SetFloat(h.fDebugMode, 0.0f);
        const bool accumulated = DrawEffectPass(pDevice, effect, h.techSSRTemporal, gi.History(next).surface, width, height, kProfGITemporal);
        // View 10 runs the accumulation again into whichever half size target it does not read.
        if (debugHistory && filter.surface)
        {
            const bool rawFree = gathered != raw.texture;
            // While the trace runs, the numbers behind the colours (see GIHistoryDebug in SSR.fx), read back here.
            effect->SetFloat(h.fDebugMode, SSRTrace::Active() ? float(R.kGIHistoryDebugMode) + 0.75f : float(R.kGIHistoryDebugMode));
            const bool debugDrawn = DrawEffectPass(pDevice, effect, h.techSSRTemporal, rawFree ? raw.surface : filter.surface, width, height);
            effect->SetFloat(h.fDebugMode, 0.0f);
            if (debugDrawn) historyDebug = rawFree ? raw.texture : filter.texture;
            SSRTrace::Line("gi history debug: %.0fx%.0f, z now / last frame's copy / expected through last frame's camera / flags", width, height);
            if (historyDebug) SSRTrace::PixelProbe(pDevice, "gi history", historyDebug);
        }
        effect->SetFloat(h.fTemporalAnySurface, 0.0f);
        if (accumulated) gi.historyIndex = next;
        gi.historyFrame = accumulated ? FrameHistory::Frame() : 0;
        if (accumulated) R.GIResult = gi.History(next).texture;
    }
    else
        gi.historyFrame = 0;

    SetTargetSize(effect, h, proj, fullWidth, fullHeight);
    if (h.techGIUpsample && full.surface)
    {
        effect->SetTexture(h.SSRResultTex2D, R.GIResult);
        if (DrawEffectPass(pDevice, effect, h.techGIUpsample, full.surface, fullWidth, fullHeight, kProfGIUpsample))
            R.GIResult = full.texture;
    }

    if ((R.SSRDebugMode() == R.kGIDebugMode || historyDebug) && R.SSRDebugSurf && h.techSSRDebug)
    {
        effect->SetTexture(h.SSRResultTex2D, historyDebug ? historyDebug : R.GIResult);
        effect->SetFloat(h.fDebugMode, float(historyDebug ? R.kGIHistoryDebugMode : R.kGIDebugMode));
        R.bSSRDebugValid = DrawEffectPass(pDevice, effect, h.techSSRDebug, R.SSRDebugSurf, fullWidth, fullHeight);
    }

}
