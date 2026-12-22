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

// Both effects use the same depth and camera. Keep completed stages if a
// later MRT bind or draw fails, so the separate passes can resume there.
static bool RenderFused(IDirect3DDevice9* pDevice, ID3DXEffect* effect, const D3DMATRIX& proj, float width, float height,
                        float fullWidth, float fullHeight, Layout::Pending& pending)
{
    auto& R = PostFxResources;
    auto& h = R.SSREffectHandles;
    auto& gi = R.giWork;
    auto& shadows = R.contactWork;
    auto bindInputs = [&] {
        return SUCCEEDED(effect->SetTexture(h.SSRResultTex2D, gi.targets[pending.Source(gi.historyIndex)].texture)) &&
               SUCCEEDED(effect->SetTexture(h.ContactInTex2D, shadows.targets[pending.Source(shadows.historyIndex)].texture));
    };
    if (!bindInputs() || FAILED(effect->SetFloat(h.fDenoiseRadius, R.fSSRDenoiseRadius * 0.5f)) ||
        !DrawEffectPass(pDevice, effect, h.techGIContactDenoise, gi.targets[Layout::Filter].surface,
                        width, height, kProfGIDenoise, shadows.targets[Layout::Filter].surface))
        return false;
    pending.stage = Layout::Pending::Filtered;

    const int prev = gi.historyIndex, next = prev ^ 1;
    const int contactPrev = shadows.historyIndex, contactNext = contactPrev ^ 1;
    const bool history = FrameHistory::CanReproject(gi.historyFrame);
    if (!bindInputs() ||
        FAILED(effect->SetTexture(h.SSRAccumTex2D, gi.History(prev).texture)) ||
        FAILED(effect->SetTexture(h.ContactHistTex2D, shadows.History(contactPrev).texture)) ||
        FAILED(effect->SetFloat(h.fTemporalBlend, history ? R.fGITemporalBlend : 0.0f)) ||
        FAILED(effect->SetFloat(h.fContactBlend, pending.contactHistory ? R.fContactTemporalBlend : 0.0f)) ||
        !DrawEffectPass(pDevice, effect, h.techGIContactTemporal, gi.History(next).surface,
                        width, height, kProfGITemporal, shadows.History(contactNext).surface))
        return false;
    gi.historyIndex = next;
    gi.historyFrame = FrameHistory::Frame();
    shadows.historyIndex = contactNext;
    shadows.historyFrame = FrameHistory::Frame();
    pending.stage = Layout::Pending::Accumulated;

    if (!SetTargetSize(effect, h, proj, fullWidth, fullHeight) || !bindInputs() ||
        !DrawEffectPass(pDevice, effect, h.techGIContactUpsample, gi.targets[Layout::Full].surface,
                        fullWidth, fullHeight, kProfGIUpsample, shadows.targets[Layout::Full].surface))
        return false;
    pending = {};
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
    if (R.HelperScreenEffect(R.ScreenBounce))
    {
        if (gi.layout.size[Layout::Raw].width && gi.handoff.Observe(FrameHistory::Frame()))
            PrepareScreenTargets(nullptr, gi, Layout{});
        return skip();
    }
    if (!device || !MatchesSceneGrid(rage::GetCurrentViewport()) ||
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

export void RenderIndirectLight(ScreenLightingPass& lighting)
{
    auto* pDevice = lighting.device;
    auto& pending = lighting.pending;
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
    ViewToClipRows(vp, reprojRows);

    const float fullWidth = float(R.sceneWidth), fullHeight = float(R.sceneHeight);
    const auto grid = gi.layout.size[Layout::Raw];
    const float width = float(grid.width), height = float(grid.height);
    const D3DMATRIX proj = *(D3DMATRIX*)vp->mProjectionMatrix;
    D3DXVECTOR4 toView[3];
    // A pending contact march left this same effect on the shared grid.
    // DrawEffectPass still binds the actual shader registers on each draw.
    const bool temporal = gi.HasHistoryPair() && R.fGITemporalBlend > 0.0f;
    if ((!pending && !BindLightingMarch(vp, depth, width, height, temporal, toView)) ||
        FAILED(effect->SetTexture(h.HistoryTex2D, R.SSRHistoryTex->mD3DTexture)) ||
        FAILED(effect->SetVectorArray(h.vec4ViewToPrevClip, reprojRows, 4)))
    {
        gi.historyFrame = 0;
        return;
    }
    BindHistoryDepth(effect, h);
    // The march and both temporal paths share the scene's motion.
    // Each blend factor gates its own history independently.
    BindMotionVectors(effect, true);
    const PostFxResource::IndirectSettings settings{ R.fGIIntensity, R.fGIMaxBrightness, R.fGIOcclusion,
        R.fGIRayLength, R.fGIThickness, R.fGIMaxDistance };
    // Remove the excess gain baked into the previous scene even when
    // this frame starts a new accumulation at a different intensity.
    const float excess = R.giResultSettings.ExcessFraction();
    const bool feedback = excess > 0.0f && R.mDiffuseRT && R.mDiffuseRT->mD3DTexture &&
                          prevGI && prevGI != raw.texture;
    const bool feedbackBound = SUCCEEDED(effect->SetTexture(h.AlbedoLinearTex2D, feedback ? R.mDiffuseRT->mD3DTexture : nullptr)) &&
                               SUCCEEDED(effect->SetTexture(h.GIPrevTex2D, feedback ? prevGI : nullptr));
    // The occlusion deferred_lighting already takes off the ambient, so SSGI_PS does not take it off again.
    const bool specular = R.mSpecularRT && R.mSpecularRT->mD3DTexture;
    const float priorGain = feedback && feedbackBound ? excess : 0.0f;

    if (FAILED(effect->SetFloat(h.fGIRayLength, settings.rayLength)) ||
        FAILED(effect->SetFloat(h.fGIThickness, settings.thickness)) ||
        FAILED(effect->SetFloat(h.fGIMaxViewDistance, settings.maxDistance)) ||
        FAILED(effect->SetFloat(h.fGIIntensity, settings.intensity)) ||
        FAILED(effect->SetFloat(h.fGIMaxBrightness, settings.maxBrightness)) ||
        FAILED(effect->SetFloat(h.fGIOcclusion, settings.occlusion)) ||
        FAILED(effect->SetFloat(h.fGIRespectAO, specular ? 1.0f : 0.0f)) ||
        FAILED(effect->SetFloat(h.fGIFeedback, priorGain)) ||
        !lighting.Begin() || !DrawEffectPass(pDevice, effect, h.techSSGI, raw.surface, width, height, kProfGIMarch))
    {
        gi.historyFrame = 0;
        return;
    }

    // Both the fused and separate filters read this stamp. Keep contact
    // history independent when only the indirect light settings changed.
    if (settings != R.giResultSettings) gi.historyFrame = 0;
    R.giResultSettings = settings;

    // FusedLightingPasses: the contact shadows left waiting (RenderContactShadows) go through the same three
    // passes, each for both into two targets
    if (pending && filter.surface && full.surface && gi.HasHistoryPair() &&
        R.contactWork.targets[Layout::Filter].surface && R.contactWork.targets[Layout::Full].surface && R.contactWork.HasHistoryPair())
    {
        if (RenderFused(pDevice, effect, proj, width, height, fullWidth, fullHeight, pending))
        {
            if (R.SSRDebugMode() == R.kGIDebugMode && R.SSRDebugSurf && h.techSSRDebug)
            {
                effect->SetTexture(h.SSRResultTex2D, R.GIResult);
                effect->SetFloat(h.fDebugMode, float(R.kGIDebugMode));
                R.bSSRDebugValid = DrawEffectPass(pDevice, effect, h.techSSRDebug, R.SSRDebugSurf, fullWidth, fullHeight);
            }
            return;
        }
    }

    // Filter all four channels, including the ambient share in alpha.
    const int source = pending.Source(gi.historyIndex);
    IDirect3DTexture9* gathered = gi.targets[source].texture;
    if (source == Layout::Raw && filter.surface && R.fSSRDenoiseRadius > 0.0f && h.techSSRDenoise)
    {
        const auto denoise = BindSurfaceDenoise(effect, true, 0.0f, depth);
        if (SUCCEEDED(effect->SetTexture(h.SSRResultTex2D, gathered)) &&
            DrawEffectPass(pDevice, effect, denoise, filter.surface, width, height, kProfGIDenoise))
            gathered = filter.texture;
    }

    R.GIResult = gathered;
    R.nGIResultFrame = FrameHistory::Frame();
    IDirect3DTexture9* historyDebug = nullptr;
    // Without temporal blending the upsample already clears the sky.
    if (!gi.HasHistoryPair())
        gi.historyFrame = 0;
    else if (pending.stage != Layout::Pending::Accumulated)
    {
        const int prev = gi.historyIndex, next = prev ^ 1;
        const bool history = FrameHistory::CanReproject(gi.historyFrame);
        // The SSR pass can leave the menu's debug view in fDebugMode.
        const bool bound = SUCCEEDED(effect->SetTexture(h.SSRResultTex2D, gathered)) &&
                           SUCCEEDED(effect->SetTexture(h.SSRAccumTex2D, gi.History(prev).texture)) &&
                           SUCCEEDED(effect->SetFloat(h.fTemporalBlend, history ? R.fGITemporalBlend : 0.0f)) &&
                           SUCCEEDED(effect->SetFloat(h.fTemporalAnySurface, 1.0f)) &&
                           SUCCEEDED(effect->SetFloat(h.fDebugMode, 0.0f));
        const bool accumulated = bound && DrawEffectPass(pDevice, effect, h.techSSRTemporal, gi.History(next).surface,
                                                         width, height, kProfGITemporal);
        // View 10 runs the accumulation again into whichever half size target it does not read.
        if (bound && debugHistory && filter.surface)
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

    const bool fullGrid = SetTargetSize(effect, h, proj, fullWidth, fullHeight);
    if (fullGrid && h.techGIUpsample && full.surface)
    {
        if (SUCCEEDED(effect->SetTexture(h.SSRResultTex2D, R.GIResult)) &&
            DrawEffectPass(pDevice, effect, h.techGIUpsample, full.surface, fullWidth, fullHeight, kProfGIUpsample))
            R.GIResult = full.texture;
    }

    if ((R.SSRDebugMode() == R.kGIDebugMode || historyDebug) && R.SSRDebugSurf && h.techSSRDebug)
    {
        effect->SetTexture(h.SSRResultTex2D, historyDebug ? historyDebug : R.GIResult);
        effect->SetFloat(h.fDebugMode, float(historyDebug ? R.kGIHistoryDebugMode : R.kGIDebugMode));
        R.bSSRDebugValid = DrawEffectPass(pDevice, effect, h.techSSRDebug, R.SSRDebugSurf, fullWidth, fullHeight);
    }

}
