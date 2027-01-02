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

export module wetground;

import common;
import comvars;
import d3dx9_43;
import framegeneration;
import framehistory;
import grasswind;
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

using namespace PostFxProfiler;
using namespace PostFxPass;

// Wet ground (WetGround.fx), after depth capture at the end of the G-buffer pass. Copies
// _DEFERRED_GBUFFER_0_ to _2_ and draws them back wet, darker and glossier, with puddles and the
// rain's rings, before any light reads them. Only while anything is wet; the wetness follows
// CWeather::Rain (0.3 drizzle, 0.7 rain, 1.0 a storm) up over WetGroundWetting seconds and down
// over WetGroundDrying. Leaves the device as it found it.
export void RenderWetGround(IDirect3DDevice9* pDevice)
{
    auto& R = PostFxResources;
    R.wetMaskFrame = 0;
    auto skip = [&](const char* why) { R.szWetGroundStatus = why; };

    // The wetness, in game time, so it stands still while the game is paused.
    const double seconds = CTimer::m_snTimeInMilliseconds ? *CTimer::m_snTimeInMilliseconds * 0.001 : 0.0;
    const float rain = CWeather::Rain ? std::clamp(*CWeather::Rain / 0.7f, 0.0f, 1.0f) : 0.0f;
    {
        const bool first = R.fWetnessTime < 0.0;
        const double dt = first ? 0.0 : std::clamp(seconds - R.fWetnessTime, 0.0, 1.0);
        R.fWetnessTime = seconds;
        if (first)
            R.fWetness = rain; // a game started or loaded in the rain starts wet
        else if (rain > R.fWetness)
            R.fWetness = R.fWetGroundWetting > 0.0f ? (std::min)(rain, R.fWetness + float(dt) / R.fWetGroundWetting) : rain;
        else if (rain < R.fWetness)
        {
            // The sky direction remains solar when the directional light switches to the moon.
            const auto& sun = rage::grmShaderInfo::getShaderParamData(R.CloudSunDirectionIdx);
            const float altitude = sun.size() >= 3 ? std::clamp(sun[1], 0.0f, 1.0f) : 0.0f;
            const float evaporation = 1.0f + altitude * (1.0f - std::clamp(R.Cloud.coverage, 0.0f, 1.0f));
            R.fWetness = R.fWetGroundDrying > 0.0f ? (std::max)(rain, R.fWetness - float(dt) * evaporation / R.fWetGroundDrying) : rain;
        }
    }

    // Grass also uses the albedo copy before motion. Keep it through brief
    // gaps in visible blades, even when wet ground is disabled or has dried.
    auto inactive = [&](const char* why)
    {
        R.ReleaseWetCopies(R.lastGrassCopy && FrameHistory::Frame() - R.lastGrassCopy < 60);
        skip(why);
    };
    if (R.fWetGround <= 0.0f)
        return inactive("off in the ini");
    if (!R.WetWeatherEnabled())
        return inactive("off in the menu");
    if (!R.WetGroundEffect)
        return inactive("no effect");
    if (R.fWetness <= 0.0f && R.WetGroundDebug() != 1)
        return inactive("dry");
    if (R.bInteriorScene && R.WetGroundDebug() != 1)
        return skip("interior");
    if (!pDevice || !R.mDiffuseRT || !R.mNormalRT || !R.mSpecularRT || !R.mMaterialIdRT || !R.mDiffuseRT->mD3DTexture ||
        !R.mNormalRT->mD3DTexture || !R.mSpecularRT->mD3DTexture || !R.mMaterialIdRT->mD3DTexture)
        return skip("no G-buffer");
    auto noise = R.CloudNoiseTex();
    if (!noise)
        return skip("no noise texture");
    rage::grcViewport* vp = rage::GetCurrentViewport();
    if (!vp)
        return skip("no viewport");

    auto* depth = LightingDepth();
    if (!depth || !(vp->mNearClip > 0.0f) || !(vp->mFarClip > vp->mNearClip))
        return skip("no depth");

    ProfilerScope timed(pDevice, kProfWetGround);
    struct Surfaces
    {
        IDirect3DSurface9* items[3]{};
        ~Surfaces() { for (auto& item : items) SAFE_RELEASE(item); }
    } targets;
    D3DSURFACE_DESC desc[3]{};
    {
        ProfilerScope copies(pDevice, kProfWetGroundCopies);
        IDirect3DTexture9* gbuffer[] = { R.mDiffuseRT->mD3DTexture, R.mNormalRT->mD3DTexture, R.mSpecularRT->mD3DTexture };
        for (int i = 0; i < 3; ++i)
        {
            auto& target = targets.items[i];
            if (FAILED(gbuffer[i]->GetSurfaceLevel(0, &target)) || !target || FAILED(target->GetDesc(&desc[i])) ||
                desc[i].Width != desc[0].Width || desc[i].Height != desc[0].Height ||
                !R.wetCopies[i].CopyFrom(pDevice, target, desc[i]))
                return skip("could not copy the G-buffer");
        }
    }
    // A missing reflection mask must not disable the wet material.
    if (R.SSREnabled() || R.RTReflectionsEnabled())
        R.wetMask.Ensure(pDevice, desc[0].Width, desc[0].Height, D3DFMT_A8R8G8B8);
    else
        R.wetMask.Release();

    ID3DXEffect* effect = R.WetGroundEffect;
    const float width = float(desc[0].Width), height = float(desc[0].Height);
    const D3DMATRIX& proj = *(const D3DMATRIX*)vp->mProjectionMatrix;
    const D3DXVECTOR4 projInfo = ProjInfo(proj, width, height);
    effect->SetVector(effect->GetParameterByName(nullptr, "vec4ProjInfo"), &projInfo);
    effect->SetFloat(effect->GetParameterByName(nullptr, "fNearPlane"), vp->mNearClip);
    effect->SetFloat(effect->GetParameterByName(nullptr, "fLogDepthRange"), FrameHistory::LogDepthRange(vp->mNearClip, vp->mFarClip));
    {
        const D3DXMATRIX& viewInv = *(const D3DXMATRIX*)vp->mViewInverseMatrix;
        D3DXVECTOR4 toView[3];
        WorldToViewRows(vp, toView);
        const D3DXVECTOR4 worldX(toView[0].x, toView[1].x, toView[2].x, viewInv.m[3][0]);
        const D3DXVECTOR4 worldY(toView[0].y, toView[1].y, toView[2].y, viewInv.m[3][1]);
        const D3DXVECTOR4 worldZ(toView[0].z, toView[1].z, toView[2].z, viewInv.m[3][2]);
        effect->SetVector(effect->GetParameterByName(nullptr, "vec4WorldX"), &worldX);
        effect->SetVector(effect->GetParameterByName(nullptr, "vec4WorldY"), &worldY);
        effect->SetVector(effect->GetParameterByName(nullptr, "vec4WorldZ"), &worldZ);
    }
    // The rings' clock wraps every 1000 s, where a frame's jump goes unseen among the rings.
    const D3DXVECTOR4 wet(R.fWetness * R.fWetGround, R.fWetGroundPuddles, rain, float(std::fmod(seconds, 1000.0)));
    effect->SetVector(effect->GetParameterByName(nullptr, "vec4Wet"), &wet);
    const float material[] = { 1.0f - R.fWetPuddleRoughness, R.fWetPuddleSpecular };
    effect->SetFloatArray(effect->GetParameterByName(nullptr, "puddleMaterial"), material, 2);
    const float weather[] = { R.Cloud.wind, float(R.nWetVariation) };
    effect->SetFloatArray(effect->GetParameterByName(nullptr, "vec2Weather"),weather,2);
    const D3DXVECTOR4 shape(1.0f / R.fWetGroundPuddleSize, R.fWetGroundRipples, 15.0f, R.fWetGroundDarkening);
    effect->SetVector(effect->GetParameterByName(nullptr, "vec4Shape"), &shape);
    const int mask = R.nWetGroundMaterials;
    const D3DXVECTOR4 allow0(float(mask & 1), float((mask >> 1) & 1), float((mask >> 2) & 1), float((mask >> 3) & 1));
    const D3DXVECTOR4 allow1(float((mask >> 4) & 1), float((mask >> 5) & 1), float((mask >> 6) & 1), float((mask >> 7) & 1));
    effect->SetVector(effect->GetParameterByName(nullptr, "vec4Allow0"), &allow0);
    effect->SetVector(effect->GetParameterByName(nullptr, "vec4Allow1"), &allow1);
    effect->SetFloat(effect->GetParameterByName(nullptr, "fDebug"), float(R.WetGroundDebug()));

    auto tracks = GrassShared::TrampleTexture;
    const D3DXVECTOR4 trackGrid(tracks ? 1.0f / GrassShared::TrampleGridSide : 0.0f,
        GrassShared::TrampleUVOffset[0], GrassShared::TrampleUVOffset[1], RenderScale::EffectPressure());
    effect->SetVector(effect->GetParameterByName(nullptr, "vec4TrackGrid"), &trackGrid);
    const float pixelSize[] = { 1.0f / width, 1.0f / height };
    effect->SetFloatArray(effect->GetParameterByName(nullptr, "vec2WetPixel"), pixelSize, 2);
    // OnGBufferEnd already saves sampler zero and the first two color masks.
    SavedSamplerRange<1, 6> samplers(pDevice);
    SavedFullscreenConstants constants(pDevice);
    static constexpr RenderStateValue writes[] =
    {
        { D3DRS_COLORWRITEENABLE2, 0x0F }, { D3DRS_COLORWRITEENABLE3, 0x0F },
    };
    AppliedRenderStates masks(pDevice, writes);
    if (!samplers.saved || !constants.saved || !masks) return skip("could not save device state");
    for (auto [state, value] : kSSRRenderStates)
        if (FAILED(pDevice->SetRenderState(state, value))) return skip("render state failed");
    if (FAILED(pDevice->SetRenderState(D3DRS_COLORWRITEENABLE1, 0x0F)) ||
        FAILED(pDevice->SetDepthStencilSurface(nullptr)) || FAILED(pDevice->SetRenderTarget(3, nullptr)))
        return skip("MRT setup failed");
    for (DWORD i = 0; i < 3; ++i)
        if (FAILED(pDevice->SetRenderTarget(i, targets.items[i]))) return skip("G-buffer bind failed");
    D3DVIEWPORT9 viewport = { 0, 0, desc[0].Width, desc[0].Height, 0.0f, 1.0f };
    if (FAILED(pDevice->SetViewport(&viewport)) || FAILED(pDevice->SetVertexShader(nullptr)) ||
        FAILED(pDevice->SetFVF(kScreenVertexFVF))) return skip("quad setup failed");

    ProfilerScope timedPass(pDevice, kProfWetGroundPass);
    const bool maskBound = R.wetMask && SUCCEEDED(pDevice->SetRenderTarget(3, R.wetMask.surface));
    const FixedSampler inputs[] =
    {
        { depth }, { R.wetCopies[0].texture }, { R.wetCopies[1].texture }, { R.wetCopies[2].texture },
        { R.mMaterialIdRT->mD3DTexture }, { noise, D3DTEXF_LINEAR, D3DTADDRESS_WRAP, D3DTEXF_LINEAR },
        { tracks, D3DTEXF_LINEAR },
    };
    const bool drawn = DrawFixedSamplerPass(pDevice, effect, effect->GetTechniqueByName("Wet"), inputs, ScreenQuad::Full(width, height));
    if (maskBound && SUCCEEDED(pDevice->SetRenderTarget(3, nullptr)) && drawn)
        R.wetMaskFrame = FrameHistory::Frame();
    R.szWetGroundStatus = drawn ? "drawn" : "draw failed";
}
