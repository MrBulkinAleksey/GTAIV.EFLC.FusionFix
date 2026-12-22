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

export module skinscattering;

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

// Skin scattering in the fog pass.

// As the fog pass begins, once every light is drawn: scatters the light under the skin of
// scene, the lit scene the fog pass reads (see SkinLight_PS in SSR.fx), and returns the scene
// with it, or null when it does not run. SSR Debug 9 shows what counts as skin.
export IDirect3DBaseTexture9* RenderSkinScattering(IDirect3DDevice9* pDevice, IDirect3DBaseTexture9* scene)
{
    auto& R = PostFxResources;
    auto& h = R.SSREffectHandles;
    ID3DXEffect* effect = R.SSREffect;
    auto& light = R.skinLight;
    const bool enabled = R.SkinScatteringEnabled() && R.fSkinScatteringStrength > 0.0f &&
        effect && h.techSkinLight && h.techSkinScatter && h.techSkinScatterFinal;
    if (!enabled && (light.width || light.failedAt))
    {
        if (effect && h.SkinLightTex2D) effect->SetTexture(h.SkinLightTex2D, nullptr);
        light.Release();
    }
    const bool debug = R.SSRDebugMode() == R.kSkinDebugMode && R.SSRDebugSurf && h.techSkinDebug;
    if ((!enabled && !debug) || !pDevice || !effect || !scene || scene->GetType() != D3DRTYPE_TEXTURE ||
        !R.mMaterialIdRT || !R.mMaterialIdRT->mD3DTexture)
        return nullptr;

    D3DSURFACE_DESC sceneDesc{};
    if (FAILED(static_cast<IDirect3DTexture9*>(scene)->GetLevelDesc(0, &sceneDesc)) ||
        sceneDesc.Width != R.sceneWidth || sceneDesc.Height != R.sceneHeight)
        return nullptr;
    const float width = float(sceneDesc.Width);
    const float height = float(sceneDesc.Height);
    // Debug 9 can still display the mask over the original scene without a blur.
    auto* depth = enabled ? LightingDepth() : nullptr;
    const bool scatter = depth && R.mDiffuseRT && R.mDiffuseRT->mD3DTexture && R.SkinCamera[2] > 0.0f &&
        EnsurePassTargets(pDevice, light, sceneDesc.Width, sceneDesc.Height);
    if (!scatter && !debug) return nullptr;

    if (FAILED(effect->SetTexture(h.SceneTex2D, scene)) ||
        FAILED(effect->SetTexture(h.SkinIDTex2D, R.mMaterialIdRT->mD3DTexture)))
        return nullptr;

    ScreenSpacePass pass(pDevice, kSSRRenderStates);
    if (!pass) return nullptr;

    IDirect3DBaseTexture9* result = nullptr;
    if (scatter)
    {
        if (FAILED(effect->SetTexture(h.AlbedoTex2D, R.mDiffuseRT->mD3DTexture)) ||
            FAILED(effect->SetTexture(h.DepthTex2D, depth)) ||
            FAILED(effect->SetFloat(h.fSkinStrength, R.fSkinScatteringStrength)))
            return nullptr;
        if (!SetDepthRange(effect, h, R.SkinCamera[2], R.SkinCamera[3]) ||
            !DrawEffectPass(pDevice, effect, h.techSkinLight, light.targets[0].surface, width, height, kProfSkinLight))
            return nullptr;
        // A kernel unit is half SkinScatteringWidth, and a metre at view depth 1 spans _11 / 2
        // of the screen across and _22 / 2 down.
        const float unit = R.fSkinScatteringWidth * 0.25f;
        const float dx = R.SkinCamera[0] * unit;
        const float dy = R.SkinCamera[1] * unit;
        // The outer taps are two units from the centre. Beyond this depth
        // both point-sampled passes stay inside the centre texel, with a
        // small margin for UV interpolation and half-float depth rounding.
        const float lastBlurDepth = (std::max)(dx * width, dy * height) * (2.0f / 0.49f);
        D3DXVECTOR4 step(dx, 0.0f, lastBlurDepth, R.fSkinScatteringWidth * 0.5f);
        if (FAILED(effect->SetVector(h.vec4SkinStep, &step)) ||
            FAILED(effect->SetTexture(h.SkinLightTex2D, light.targets[0].texture)) ||
            !DrawEffectPass(pDevice, effect, h.techSkinScatter, light.targets[1].surface, width, height, kProfSkinScatter))
            return nullptr;
        step.x = 0.0f;
        step.y = dy;
        if (FAILED(effect->SetVector(h.vec4SkinStep, &step)) ||
            FAILED(effect->SetTexture(h.SkinLightTex2D, light.targets[1].texture)) ||
            !DrawEffectPass(pDevice, effect, h.techSkinScatterFinal, light.targets[0].surface, width, height, kProfSkinFinal))
            return nullptr;
        result = light.targets[0].texture;
    }
    SSRTrace::Line("skin: scatter %d, near %.4f far %.1f", int(scatter), R.SkinCamera[2], R.SkinCamera[3]);

    if (debug)
    {
        R.bSSRDebugValid = SUCCEEDED(effect->SetTexture(h.SkinLightTex2D, result ? result : scene)) &&
            DrawEffectPass(pDevice, effect, h.techSkinDebug, R.SSRDebugSurf, width, height);
    }

    return result;
}
