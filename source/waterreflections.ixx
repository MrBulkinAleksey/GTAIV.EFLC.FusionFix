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
#include <limits>
#include <random>
#include <regex>
#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <vector>
#include <unordered_map>
#include "FusionLog.hpp"
#include "coast_survey.hpp"
#include "raytracing_scene_protocol.hpp"

export module waterreflections;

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

// SSR on the water, its mask and the rain's rings on it.

// Water drawn at a local elevation (e.g. the park lake) need not be at the
// global ocean level. Query the gameplay world on the game thread, without
// waves: the reflection shader already applies the wave texture to the normal.
static constexpr float kUnknownWaterLevel = std::numeric_limits<float>::quiet_NaN();
static std::atomic<float> localWaterLevel{ kUnknownWaterLevel };

export void UpdateReflectionWaterLevel()
{
    if (!CTimer::ms_bScriptPause || *CTimer::ms_bScriptPause)
        return;

    auto sample = [](const float (&point)[3], float& height)
    {
        height = kUnknownWaterLevel;
        return Natives::GetWaterHeightNoWaves(point[0], point[1], point[2], &height) && std::isfinite(height);
    };
    float height = kUnknownWaterLevel;
    float eye[3]{}, player[3]{};
    const bool haveEye = GameCamera::Position(eye);
    // A pier can be a dry hole in the water grid. Keep a nearby wet point
    // across camera turns, but always query its current height again.
    static float wet[3]{};
    static bool haveWet = false;
    auto remember = [&](const float (&point)[3])
    {
        if (!sample(point, height)) return false;
        std::copy_n(point, 3, wet);
        haveWet = true;
        return true;
    };
    bool found = haveEye && remember(eye);
    const bool havePlayer = !found && CPlayer::getLocalPlayerPed && CEntity::GetPosition(CPlayer::getLocalPlayerPed(), player);
    if (havePlayer) found = remember(player);
    if (!found && havePlayer && haveWet)
    {
        const float dx = player[0] - wet[0], dy = player[1] - wet[1];
        haveWet = dx * dx + dy * dy <= 100.0f && std::abs(player[2] - wet[2]) < 10.0f && sample(wet, height);
        found = haveWet;
    }
    if (!found && havePlayer)
    {
        // Probe a fixed ring around the player even when looking straight down.
        // Throttle misses inland, where none of the probes can find water.
        static uint32_t lastSearch = 0;
        static float lastOrigin[3]{};
        const uint32_t now = GetTickCount();
        const float dx = player[0] - lastOrigin[0], dy = player[1] - lastOrigin[1];
        if (!lastSearch || now - lastSearch >= 500u || dx * dx + dy * dy >= 4.0f ||
            std::abs(player[2] - lastOrigin[2]) >= 2.0f)
        {
            lastSearch = now;
            std::copy_n(player, 3, lastOrigin);
            static constexpr float offsets[][2] = {
                {6,0}, {-6,0}, {0,6}, {0,-6}, {4.24f,4.24f}, {-4.24f,4.24f}, {4.24f,-4.24f}, {-4.24f,-4.24f}
            };
            for (const auto& offset : offsets)
            {
                const float nearby[3] = { player[0] + offset[0], player[1] + offset[1], player[2] };
                if (remember(nearby))
                {
                    found = true;
                    break;
                }
            }
        }
        if (!found && haveEye)
        {
            const float vx = player[0] - eye[0], vy = player[1] - eye[1];
            const float distance = std::sqrt(vx * vx + vy * vy);
            if (distance > 0.1f && distance < 30.0f)
            {
                const float ahead[3] = { player[0] + vx * (6.0f / distance), player[1] + vy * (6.0f / distance), player[2] };
                found = remember(ahead);
            }
        }
    }
    localWaterLevel.store(found ? height : kUnknownWaterLevel, std::memory_order_relaxed);
    if (PostFxResources.nWorldShore && PostFxResources.RTWaterFlags())
    {
        static RenderScene::WaterSampler sampler;
        RenderScene::WaterGrid next{};
        if (found && haveEye && std::isfinite(eye[0]) && std::isfinite(eye[1]) &&
            std::abs(eye[0])<100000.f && std::abs(eye[1])<100000.f)
        {
            // Survey a bounded number of new cells per game tick. Look just
            // above sea level so a high bridge does not become a beach.
            sampler.Update(eye,next,GetTickCount64(),1.f,32,[&](float x,float y,float& z) {
                float ground = kUnknownWaterLevel;
                Natives::GetGroundZFor3dCoord(x,y,height+3.f,&ground);
                const bool liquid = Natives::GetWaterHeightNoWaves(x,y,height+1.f,&z) && std::isfinite(z);
                if (liquid && (!std::isfinite(ground) || ground<z+0.07f)) return true;
                z = !std::isfinite(ground) ? kUnknownWaterLevel : ground>height+0.6f ? -65503.f : 0.f;
                return false;
            });
        }
        GtaIV::coastSurvey.Publish(next);
    }
}

static constexpr RenderStateValue kWaterSSRRenderStates[] =
{
    { D3DRS_ZENABLE,          FALSE },
    { D3DRS_SCISSORTESTENABLE, FALSE },
    { D3DRS_CLIPPLANEENABLE,   0 },
    { D3DRS_FILLMODE,          D3DFILL_SOLID },
    { D3DRS_SRGBWRITEENABLE,   FALSE },
    { D3DRS_ZWRITEENABLE,     FALSE },
    { D3DRS_ALPHATESTENABLE,  FALSE },
    { D3DRS_STENCILENABLE,    FALSE },
    { D3DRS_FOGENABLE,        FALSE },
    { D3DRS_CLIPPING,         FALSE },
    { D3DRS_CULLMODE,         D3DCULL_NONE },
    { D3DRS_ALPHABLENDENABLE, TRUE },
    { D3DRS_SEPARATEALPHABLENDENABLE, FALSE },
    { D3DRS_BLENDOP,          D3DBLENDOP_ADD },
    { D3DRS_SRCBLEND,         D3DBLEND_SRCALPHA },
    { D3DRS_DESTBLEND,        D3DBLEND_INVSRCALPHA },
    // A dark hit must be able to replace a bright sky reflection. Leave scene alpha untouched.
    { D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE },
};

static bool CopyWaterColour(IDirect3DDevice9* device, IDirect3DSurface9* source, int index)
{
    auto* texture = PostFxResources.WaterMaskTex[index];
    IDirect3DSurface9* target = nullptr;
    const bool ok = texture && SUCCEEDED(texture->GetSurfaceLevel(0, &target)) &&
                    SUCCEEDED(device->StretchRect(source, nullptr, target, nullptr, D3DTEXF_NONE));
    SAFE_RELEASE(target);
    return ok;
}

// Keep the source alive across the game's water draw. A second view can
// have the same size, but cannot supply the other half of the mask.
export IDirect3DSurface9* BeginWaterMask(IDirect3DDevice9* device)
{
    auto& R = PostFxResources;
    IDirect3DSurface9* source = nullptr;
    if (!device || !R.SSRSurf || FAILED(device->GetRenderTarget(0, &source)) || !source)
        return nullptr;
    D3DSURFACE_DESC desc{}, screen{};
    if (FAILED(source->GetDesc(&desc)) || FAILED(R.SSRSurf->GetDesc(&screen)) ||
        desc.Width != RenderScale::ToRenderWidth(screen.Width) || desc.Height != RenderScale::ToRenderHeight(screen.Height))
    {
        source->Release();
        return nullptr;
    }

    if (desc.Width != R.WaterMaskDesc.Width || desc.Height != R.WaterMaskDesc.Height || desc.Format != R.WaterMaskDesc.Format)
    {
        if (!Upscaler::TargetCopiesComplete(R.WaterGuide))
        {
            source->Release();
            return nullptr;
        }
        R.ReleaseWaterMask();
    }
    for (auto& texture : R.WaterMaskTex)
    {
        if (!texture && FAILED(RealDevice(device)->CreateTexture(desc.Width, desc.Height, 1, D3DUSAGE_RENDERTARGET,
                                                                 desc.Format, D3DPOOL_DEFAULT, &texture, nullptr)))
        {
            R.ReleaseWaterMask();
            source->Release();
            return nullptr;
        }
    }
    R.WaterMaskDesc = desc;
    if (CopyWaterColour(device, source, 0)) return source;
    source->Release();
    return nullptr;
}

// The rain's rings on open water (water_rain_rings.patch, c178), set right before the water is
// drawn, through the game's device wrapper and the real device alike: set on the real device
// alone at the end of the G-buffer pass, the water never saw them. x their strength while it
// rains (WetGroundDebug 2: four times full, rain or not), y the clock, zw their fade from 25 to 40 m: the
// water is mostly seen from a quay, further off than puddles.
static std::array<float, 4> WaterRainRings()
{
    auto& R = PostFxResources;
    const double seconds = CTimer::m_snTimeInMilliseconds ? *CTimer::m_snTimeInMilliseconds * 0.001 : 0.0;
    const float rain = CWeather::Rain ? std::clamp(*CWeather::Rain / 0.7f, 0.0f, 1.0f) : 0.0f;
    float rings = R.fWetGround > 0.0f && R.WetWeatherEnabled() ? rain * R.fWetGroundRipples : 0.0f;
    if (R.WetGroundDebug() == 2)
        rings = 4.0f; // unmissable, in any weather
    return { rings, float(std::fmod(seconds, 1000.0)), -1.0f / 15.0f, 40.0f / 15.0f };
}

export void SetWaterRainRings()
{
    auto pDevice = rage::grcDevice::GetD3DDevice();
    if (!pDevice)
        return;
    const auto c178 = WaterRainRings();
    pDevice->SetPixelShaderConstantF(178, c178.data(), 1);
    std::memcpy(PostFxResources.WaterRingsLast, c178.data(), sizeof(PostFxResources.WaterRingsLast));
    ++PostFxResources.nWaterRingDraws;
    if (auto real = RealDevice(pDevice); real != pDevice)
        real->SetPixelShaderConstantF(178, c178.data(), 1);
}

export bool WaterSSRReady()
{
    const auto& R = PostFxResources;
    return R.bSSRReprojValid && R.WaterSSREnabled() && R.SSRHistoryTex && R.SSRHistoryTex->mD3DTexture &&
        (R.bSSRHistoryThisFrame || FrameHistory::CanReproject(R.nSSRHistoryFrame));
}

export void RenderWaterReflections(IDirect3DSurface9* beforeWater)
{
    auto& R = PostFxResources;

    R.waterGuideFrame = 0;
    const auto waterFlags = R.RTWaterFlags();
    const bool capture = waterFlags && TemporalAA::UsesRayTracingBridge();
    auto* depth = LightingDepth();
    const bool wantSsr = WaterSSRReady();
    if ((!capture && !wantSsr) || !R.SSREffect || !R.SSREffectHandles.techSSRWater || !depth)
        return;

    IDirect3DDevice9* pDevice = rage::grcDevice::GetD3DDevice();
    rage::grcViewport* vp = rage::GetCurrentViewport();
    if (!pDevice || !vp)
        return;

    const D3DXMATRIX& viewInv = *(const D3DXMATRIX*)vp->mViewInverseMatrix;

    const float localLevel = localWaterLevel.load(std::memory_order_relaxed);
    R.usedLocalWaterLevel = std::isfinite(localLevel);
    const float planeLevel = R.usedLocalWaterLevel ? localLevel : (R.pWaterLevel ? *R.pWaterLevel : 0.0f);
    const float waterLevel = planeLevel + R.fSSRWaterLevelOffset;
    R.lastWaterPlane = waterLevel;

    if (viewInv.m[3][2] <= waterLevel)
        return;

    IDirect3DSurface9* afterWater = nullptr;
    const bool sameTarget = SUCCEEDED(pDevice->GetRenderTarget(0, &afterWater)) && afterWater && afterWater == beforeWater;
    SAFE_RELEASE(afterWater);
    if (!sameTarget || !CopyWaterColour(pDevice, beforeWater, 1))
    {
        if (capture) ++R.waterGuideFailures;
        return;
    }

    D3DMATRIX proj = *(D3DMATRIX*)vp->mProjectionMatrix;
    D3DXVECTOR4 toView[3];
    WorldToViewRows(vp, toView);
    const D3DXVECTOR4 plane(toView[0].z, toView[1].z, toView[2].z, viewInv.m[3][2] - waterLevel);

    const float width = float(R.WaterMaskDesc.Width);
    const float height = float(R.WaterMaskDesc.Height);

    auto& h = R.SSREffectHandles;
    ID3DXEffect* effect = R.SSREffect;

    if (FAILED(effect->SetTexture(h.DepthTex2D, depth)) || !SetTargetSize(effect, h, proj, width, height) ||
        !SetDepthRange(effect, h, vp->mNearClip, vp->mFarClip)) return;

    // Missing colour history still permits the independent DXR guide.
    bool ssr = false;
    if (wantSsr)
    {
        // History and depth come from this frame's fog pass if it already ran.
        D3DXVECTOR4 rows[4];
        if (R.bSSRHistoryThisFrame) ViewToClipRows(vp, rows, true);
        ssr = SUCCEEDED(effect->SetTexture(h.HistoryTex2D, R.SSRHistoryTex->mD3DTexture)) &&
              BindReprojection(effect, h, R.bSSRHistoryThisFrame ? rows : R.SSRReprojRows, R.bSSRHistoryThisFrame) &&
              SUCCEEDED(effect->SetTexture(h.SkinIDTex2D, R.mMaterialIdRT ? R.mMaterialIdRT->mD3DTexture : nullptr)) &&
              SUCCEEDED(effect->SetFloat(h.fMaxDistance, R.fSSRMaxDistance)) &&
              SUCCEEDED(effect->SetFloat(h.fThickness, R.fSSRThickness)) &&
              SUCCEEDED(effect->SetFloat(h.fEdgeFade, R.fSSREdgeFade)) &&
              SUCCEEDED(effect->SetFloat(h.fWaterIntensity, R.fSSRWaterIntensity)) &&
              SUCCEEDED(effect->SetFloat(h.fWaterBlur, R.fSSRWaterBlur));
    }
    if (!capture && !ssr) return;
    // The effect retains old constants on failure. Never stamp a guide
    // reconstructed with the previous camera as current.
    const D3DXVECTOR4 worldX(toView[0].x, toView[1].x, toView[2].x, viewInv.m[3][0]);
    const D3DXVECTOR4 worldY(toView[0].y, toView[1].y, toView[2].y, viewInv.m[3][1]);
    if (FAILED(effect->SetTexture(h.PreWaterTex2D, R.WaterMaskTex[0])) ||
        FAILED(effect->SetTexture(h.PostWaterTex2D, R.WaterMaskTex[1])) ||
        FAILED(effect->SetVector(h.vec4WaterPlane, &plane)) ||
        FAILED(effect->SetVectorArray(h.vec4WaterToView, toView, 3)) ||
        FAILED(effect->SetVector(h.vec4WaterWorldX, &worldX)) ||
        FAILED(effect->SetVector(h.vec4WaterWorldY, &worldY))) return;

    ScreenSpacePass state(pDevice, kWaterSSRRenderStates);
    const D3DVIEWPORT9 viewport{ 0, 0, DWORD(width), DWORD(height), 0.0f, 1.0f };
    if (!state || !SetTextureBoth(pDevice, 3, nullptr) || FAILED(pDevice->SetViewport(&viewport))) return;
    const ScreenQuad screenQuad = ScreenQuad::Full(width, height);

    // Take the water normal map from the actual game draw on s0.
    IDirect3DBaseTexture9* surface = state.OriginalTexture(0);
    if (FAILED(effect->SetTexture(h.SurfaceTex2D, surface)) ||
        FAILED(effect->SetFloat(h.fWaterNormalStrength, surface ? R.fSSRWaterNormalStrength : 0.0f))) return;
    // The rain's rings, as the game's water shader takes them (WaterRainRings): its reflection is
    // drawn over by this one, which hid them.
    {
        const auto rings = WaterRainRings();
        R.nWaterSsrSurface = surface ? 1 : 0;
        const D3DXVECTOR4 v(surface ? rings[0] : 0.0f, rings[1], rings[2], rings[3]);
        if (FAILED(effect->SetVector(h.vec4WaterRings, &v))) return;
    }

    UINT passes = 0;
    if (FAILED(effect->SetTechnique(h.techSSRWater)) || FAILED(effect->Begin(&passes, D3DXFX_DONOTSAVESTATE))) return;
    bool captured = false;
    if (capture && passes >= 3)
    {
        const auto& desc = R.WaterMaskDesc;
        if (!R.WaterGuide)
            RealDevice(pDevice)->CreateTexture(desc.Width, desc.Height, 1, D3DUSAGE_RENDERTARGET,
                D3DFMT_A16B16G16R16F, D3DPOOL_DEFAULT, &R.WaterGuide, nullptr);
        IDirect3DSurface9* guide = nullptr;
        if (R.WaterGuide && SUCCEEDED(R.WaterGuide->GetSurfaceLevel(0, &guide)))
        {
            if (ssr)
            {
                // Both MRTs share the same blend mode. Premultiplied water
                // overlays the scene and the guide blends over zero.
                static constexpr RenderStateValue hybrid[] = { { D3DRS_SRCBLEND, D3DBLEND_ONE } };
                AppliedRenderStates blend(pDevice, hybrid);
                if (blend && SUCCEEDED(pDevice->ColorFill(guide, nullptr, 0)))
                {
                    SecondTarget second(pDevice, guide);
                    if (second)
                    {
                        // Only the paired water trace can recover the hidden side.
                        // Restore the ordinary march before any SSR-only fallback.
                        const bool preferRay = R.bSSRPassThinObjects && FrameHistory::Current().Valid &&
                            RayTracingSceneProtocol::WaterFlags::Reflects(waterFlags,R.fRTWaterIntensity);
                        if (preferRay) effect->SetFloat(h.fPassThinObjects, 0.f);
                        captured = DrawBoundEffectPass(pDevice, effect, 1, screenQuad);
                        if (preferRay) effect->SetFloat(h.fPassThinObjects, 1.f);
                    }
                }
            }
            else
            {
                // GuideOnly writes every pixel, including zero outside water.
                // No scene colour traffic or clear is needed.
                static constexpr RenderStateValue direct[] = {
                    { D3DRS_ALPHABLENDENABLE, FALSE }, { D3DRS_COLORWRITEENABLE, 0xF }
                };
                AppliedRenderStates overwrite(pDevice, direct);
                captured = overwrite && SUCCEEDED(pDevice->SetRenderTarget(0, guide)) && DrawBoundEffectPass(pDevice, effect, 2, screenQuad);
            }
        }
        SAFE_RELEASE(guide);
    }
    if (ssr && !captured && passes) DrawBoundEffectPass(pDevice, effect, 0, screenQuad);
    if (FAILED(effect->End())) captured = false;
    if (capture)
    {
        const auto& view = FrameHistory::Current();
        if (captured && view.Valid)
        {
            R.waterGuideFrame = FrameHistory::Frame();
            memcpy(R.waterGuideCamera, &view.ViewProjectionNoJitter._11, sizeof(R.waterGuideCamera));
            ++R.waterGuideCaptures;
        }
        else
            ++R.waterGuideFailures;
    }
}
