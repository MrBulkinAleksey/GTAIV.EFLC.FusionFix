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
#include <utility>
#include <unordered_map>
#include "FusionLog.hpp"

export module contactshadows;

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

// Contact shadows towards the sun (SSR.fx's contact passes) for deferred lighting.

using Layout = PostFxResource::LightingLayout;

// Contact occlusion is scalar, including the debug view. The history is
// filtered and the fused path pairs its outputs with RGBA16F indirect light.
static bool SupportsScalarContacts(IDirect3DDevice9* device)
{
    auto* real = RealDevice(device);
    D3DCAPS9 caps{};
    D3DDEVICE_CREATION_PARAMETERS cp{};
    IDirect3D9* d3d = nullptr;
    if (FAILED(real->GetDeviceCaps(&caps)) || !(caps.PrimitiveMiscCaps & D3DPMISCCAPS_MRTINDEPENDENTBITDEPTHS) ||
        FAILED(real->GetCreationParameters(&cp)) || FAILED(real->GetDirect3D(&d3d)) || !d3d)
        return false;
    D3DDISPLAYMODE mode{};
    const bool supported = SUCCEEDED(d3d->GetAdapterDisplayMode(cp.AdapterOrdinal, &mode)) &&
        SUCCEEDED(d3d->CheckDeviceFormat(cp.AdapterOrdinal, cp.DeviceType, mode.Format,
            D3DUSAGE_RENDERTARGET | D3DUSAGE_QUERY_FILTER, D3DRTYPE_TEXTURE, D3DFMT_R16F));
    d3d->Release();
    return supported;
}

// The march's result (raw) smoothed, accumulated over frames and brought up to full size (width, height) when it
// was marched at half size, into ContactResult. The effect holds the march's depth, depth range and target size.
static void ContactPostChain(IDirect3DDevice9* pDevice, rage::grcViewport* vp, IDirect3DTexture9* raw, bool accumWasValid,
                             bool half)
{
    auto& R = PostFxResources;
    auto& work = R.contactWork;
    auto& h = R.SSREffectHandles;
    ID3DXEffect* effect = R.SSREffect;
    const auto grid = work.layout.size[Layout::Raw];
    const float passWidth = float(grid.width), passHeight = float(grid.height);
    const float width = float(R.sceneWidth), height = float(R.sceneHeight);
    const auto& filter = work.targets[Layout::Filter];
    const auto& full = work.targets[Layout::Full];

    // The same depth aware smoothing SSR uses; the raw result has alpha 1 everywhere, so
    // it is a plain weighted blur. The radius is in full size pixels.
    IDirect3DTexture9* result = raw;
    if (filter.surface)
    {
        effect->SetTexture(h.SSRResultTex2D, result);
        effect->SetFloat(h.fDenoiseRadius, half ? R.fSSRDenoiseRadius * 0.5f : R.fSSRDenoiseRadius);
        effect->SetFloat(h.fDenoiseSSROnly, 0.0f);
        if (DrawEffectPass(pDevice, effect, h.techSSRDenoise, filter.surface, passWidth, passHeight, kProfContactDenoise))
            result = filter.texture;
    }

    if (work.HasHistoryPair())
    {
        const int prev = work.historyIndex, next = prev ^ 1;
        if (!accumWasValid)
        {
            // ContactTemporal_PS would only copy red. The raw, filtered
            // and history targets all have the same size and format.
            auto& current = work.targets[result == raw ? Layout::Raw : Layout::Filter];
            std::swap(current, work.targets[Layout::History0 + next]);
        }
        else
        {
            D3DXVECTOR4 reprojRows[4];
            ViewToClipRows(vp, FrameHistory::Previous().ViewProjection, reprojRows);
            effect->SetTexture(h.SSRResultTex2D, result);
            effect->SetTexture(h.SSRAccumTex2D, work.History(prev).texture);
            BindHistoryDepth(effect, h);
            effect->SetVectorArray(h.vec4ViewToPrevClip, reprojRows, 4);
            BindMotionVectors(effect, true);
            effect->SetFloat(h.fTemporalBlend, R.fContactTemporalBlend);
            if (DrawEffectPass(pDevice, effect, h.techContactTemporal, work.History(next).surface, passWidth, passHeight, kProfContactTemporal))
                result = work.History(next).texture;
        }
        if (result == work.History(next).texture)
        {
            work.historyIndex = next;
            work.historyFrame = FrameHistory::Frame();
        }
    }

    if (half && full.surface)
    {
        SetTargetSize(effect, h, *(const D3DMATRIX*)vp->mProjectionMatrix, width, height);
        effect->SetTexture(h.SSRResultTex2D, result);
        if (DrawEffectPass(pDevice, effect, h.techContactUpsample, full.surface, width, height, kProfContactUpsample))
            result = full.texture;
    }
    R.ContactResult = result;

    if (R.SSRDebugMode() == R.kContactDebugMode && R.SSRDebugSurf && h.techSSRDebug)
    {
        effect->SetTexture(h.SSRResultTex2D, result);
        effect->SetFloat(h.fDebugMode, float(R.kContactDebugMode));
        R.bSSRDebugValid = DrawEffectPass(pDevice, effect, h.techSSRDebug, R.SSRDebugSurf, width, height);
    }

    R.bContactValid = true;
}

// Local light constants are needed even when DXR owns the sun shadows.
export void RenderContactShadows(bool fuse)
{
    auto& R = PostFxResources;
    R.bContactValid = false;
    R.ContactResult = nullptr;
    R.ContactPending = nullptr;
    // The history stays usable only if this frame accumulates too; any return below drops it.
    auto& work = R.contactWork;
    bool accumWasValid = FrameHistory::CanReproject(work.historyFrame);
    work.historyFrame = 0;

    auto* vp = rage::GetCurrentViewport();
    const bool enabled = R.ContactShadowsEnabled();
    // For the light shaders, whatever becomes of the sun's pass below.
    {
        // Only with every night shadow on in the menu (Extra Night Shadows with vehicle night
        // shadows): with fewer, cars have no night shadow for them to meet, only a dark halo.
        const bool local = vp && R.bLocalContactShadows && enabled && R.AllNightShadowsEnabled() &&
                           R.fLocalContactShadowIntensity > 0.0f;
        const D3DMATRIX proj = vp ? *(const D3DMATRIX*)vp->mProjectionMatrix : D3DMATRIX{};
        // c203.yz: where the lights' step noise is read this frame. Under temporal AA it moves every frame and the
        // resolve averages it into a smooth edge; held still, the edge stayed ragged. Without it, 0: moving noise
        // would only flicker.
        const auto noise = FrameHistory::IsJittered() ? FrameHistory::NoiseOffset() : std::array<float, 2>{};
        const float consts[12] =
        {
            R.fLocalContactShadowLength, R.fLocalContactShadowThickness, R.fLocalContactShadowMaxDistance, R.fLocalContactShadowIntensity,
            proj._34, noise[0], noise[1], local ? 12345.0f : 0.0f,
            proj._11, proj._22, proj._31, proj._32,
        };
        memcpy(R.LocalContactShadowConsts, consts, sizeof(consts));
    }

    IDirect3DDevice9* pDevice = rage::grcDevice::GetD3DDevice();
    auto& h = R.SSREffectHandles;
    ID3DXEffect* effect = R.SSREffect;
    if (!enabled || R.fContactShadowIntensity <= 0.0f || !effect || !h.techContactShadows)
    {
        if (work.layout.size[Layout::Raw].width) PrepareScreenTargets(nullptr, work, Layout{});
        return;
    }
    if (R.HelperScreenEffect(R.ScreenSun) || !pDevice || !MatchesSceneGrid(vp)) return;
    auto* depth = LightingDepth();
    if (!depth) return;

    // gDirectionalLight is a RAGE global, and globals keep the same register in every
    // shader, so c17 holds the directional light the last lit draw used: the direction
    // the light travels, the reverse of the direction towards the sun.
    float light[4] = {};
    if (FAILED(pDevice->GetPixelShaderConstantF(17, light, 1)))
        return;
    const float lightLen = sqrtf(light[0] * light[0] + light[1] * light[1] + light[2] * light[2]);
    if (!(lightLen > 0.9f && lightLen < 1.1f))
        return;
    // With the sun below the horizon deferred_lighting, which lights by dot(n, -c17), shows
    // nothing, and the whole screen pass cost a frame or so for no shadow. The colour in c18
    // is no test: here it can still hold another shader's constant, and skipped the pass by day.
    if (-light[2] / lightLen <= 0.0f)
        return;
    // At night c17 is the moon's. ContactShadowsMoon 0: no contact shadows while its cascades are left out
    // (SunShadowsAtNight 0, the sun below SunShadowsMinElevation), which saves the screen pass; 1 (default)
    // keeps them, the moon's only shading of what stands on the ground then.
    if (!R.bContactShadowsMoon && !RenderSkip::bCascadesAtNight && RenderSkip::SunIsLow())
        return;

    if (!R.scalarContacts.has_value()) R.scalarContacts = SupportsScalarContacts(pDevice);
    const bool half = R.bContactShadowsHalfRes && h.techContactUpsample;
    Layout::Options options{ half, R.fSSRDenoiseRadius > 0.0f && h.techSSRDenoise,
        R.fContactTemporalBlend > 0.0f && h.techContactTemporal, *R.scalarContacts };
    auto plan = Layout::Plan(R.sceneWidth, R.sceneHeight, options);
    accumWasValid = accumWasValid && work.layout == plan;
    if (!PrepareScreenTargets(pDevice, work, plan))
    {
        if (!options.scalar) return;
        R.scalarContacts = false;
        options.scalar = false;
        accumWasValid = false;
        plan = Layout::Plan(R.sceneWidth, R.sceneHeight, options);
        if (!PrepareScreenTargets(pDevice, work, plan)) return;
    }
    const auto grid = plan.size[Layout::Raw];
    const float passWidth = float(grid.width), passHeight = float(grid.height);
    const D3DMATRIX proj = *(D3DMATRIX*)vp->mProjectionMatrix;
    D3DXVECTOR4 toView[3];
    WorldToViewRows(vp, toView);
    D3DXVECTOR4 sun(0.0f, 0.0f, 0.0f, 1.0f);
    for (int row = 0; row < 3; ++row)
        (&sun.x)[row] = -(toView[row].x * light[0] + toView[row].y * light[1] + toView[row].z * light[2]) / lightLen;

    const bool hasNormals = R.mNormalRT && R.mNormalRT->mD3DTexture;
    effect->SetTexture(h.DepthTex2D, depth);
    if (hasNormals)
        effect->SetTexture(h.NormalTex2D, R.mNormalRT->mD3DTexture);
    effect->SetFloat(h.fUseGBufferNormals, (hasNormals && R.bSSRGBufferNormals) ? 1.0f : 0.0f);
    effect->SetVectorArray(h.vec4WaterToView, toView, 3);
    SetTargetSize(effect, h, proj, passWidth, passHeight);
    SetDepthRange(effect, h, vp->mNearClip, vp->mFarClip);
    effect->SetVector(h.vec4SunView, &sun);
    effect->SetFloat(h.fStepJitter, R.bContactShadowStepJitter ? 1.0f : 0.0f);
    const bool temporal = work.HasHistoryPair();
    SetNoiseOffset(effect, temporal);
    effect->SetFloat(h.fCSLength, R.fContactShadowLength);
    effect->SetFloat(h.fCSThickness, R.fContactShadowThickness);
    effect->SetFloat(h.fCSMaxViewDistance, R.fContactShadowMaxDistance);
    effect->SetFloat(h.fCSIntensity, R.fContactShadowIntensity);
    // GPU grass is marked by its gloss in the G-buffer's specular target (221 / 1023, GpuGrass.fx)
    const bool grassMark = R.mSpecularRT && R.mSpecularRT->mD3DTexture;
    effect->SetTexture(h.SpecularTex2D, grassMark ? R.mSpecularRT->mD3DTexture : nullptr);
    effect->SetFloat(h.fCSGrassGloss, grassMark ? 221.0f : 0.0f);

    ScreenSpacePass pass(pDevice, kSSRRenderStates);
    if (!pass) return;

    const auto& target = work.targets[Layout::Raw];
    if (!DrawEffectPass(pDevice, effect, h.techContactShadows, target.surface, passWidth, passHeight, kProfContactMarch))
        return;

    // FusedLightingPasses: the rest waits for the indirect light's passes, which take both (RenderIndirectLight),
    // or for FinishContactShadows when those do not run
    if (fuse && half && temporal && work.targets[Layout::Filter].surface && work.targets[Layout::Full].surface)
    {
        R.ContactPending = target.texture;
        R.bContactPendingHistory = accumWasValid;
        return;
    }
    ContactPostChain(pDevice, vp, target.texture, accumWasValid, half);
}

// FusedLightingPasses: contact shadows marched and left waiting that the indirect light's passes did not take (it is
// off, or had no last frame's scene to gather): smoothed, accumulated and brought up to full size on their own.
export void FinishContactShadows()
{
    auto& R = PostFxResources;
    IDirect3DTexture9* raw = R.ContactPending;
    R.ContactPending = nullptr;
    IDirect3DDevice9* pDevice = rage::grcDevice::GetD3DDevice();
    rage::grcViewport* vp = rage::GetCurrentViewport();
    ID3DXEffect* effect = R.SSREffect;
    if (!raw || !pDevice || !effect || !MatchesSceneGrid(vp)) return;
    auto* depth = LightingDepth();
    if (!depth) return;
    auto& h = R.SSREffectHandles;
    const auto grid = R.contactWork.layout.size[Layout::Raw];
    const D3DMATRIX proj = *(D3DMATRIX*)vp->mProjectionMatrix;
    effect->SetTexture(h.DepthTex2D, depth);
    SetDepthRange(effect, h, vp->mNearClip, vp->mFarClip);
    SetTargetSize(effect, h, proj, float(grid.width), float(grid.height));

    ScreenSpacePass pass(pDevice, kSSRRenderStates);
    if (!pass) return;
    ContactPostChain(pDevice, vp, raw, R.bContactPendingHistory, true);
}
