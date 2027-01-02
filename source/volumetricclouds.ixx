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
#include <optional>
#include <random>
#include <regex>
#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <vector>
#include <unordered_map>
#include "FusionLog.hpp"
#include "d3d9_raster.hpp"
#include "exterior_hemisphere.hpp"

export module volumetricclouds;

import common;
import cpuscopes;
import comvars;
import d3dx9_43;
import framegeneration;
import framehistory;
import hdr;
import natives;
import pbrsky;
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

// Volumetric clouds (Clouds.fx) over the sky, in the fog pass and in reflections.

static constexpr RenderStateValue kCloudRenderStates[] =
{
    { D3DRS_ZENABLE,          FALSE },
    { D3DRS_ZWRITEENABLE,     FALSE },
    // For the reflections, which test against the sky's depth (far) instead.
    { D3DRS_ZFUNC,            D3DCMP_LESSEQUAL },
    { D3DRS_ALPHATESTENABLE,  FALSE },
    { D3DRS_STENCILENABLE,    FALSE },
    { D3DRS_FOGENABLE,        FALSE },
    { D3DRS_CLIPPING,         FALSE },
    { D3DRS_SCISSORTESTENABLE, FALSE },
    { D3DRS_CLIPPLANEENABLE, 0 },
    { D3DRS_FILLMODE, D3DFILL_SOLID },
    { D3DRS_CULLMODE,         D3DCULL_NONE },
    { D3DRS_SRGBWRITEENABLE,  FALSE },
    { D3DRS_ALPHABLENDENABLE, TRUE },
    { D3DRS_SEPARATEALPHABLENDENABLE, FALSE },
    { D3DRS_BLENDOP,          D3DBLENDOP_ADD },
    // The cloud's light plus what shows through it; RGB only, the scene alpha stays.
    { D3DRS_SRCBLEND,         D3DBLEND_ONE },
    { D3DRS_DESTBLEND,        D3DBLEND_SRCALPHA },
    { D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE },
    // The march's second target.
    { D3DRS_COLORWRITEENABLE1, 0xF },
};

static PostFxResource::CloudReflectionHalfTarget* ReflectionHalfTarget(IDirect3DDevice9* device, float width, float height)
{
    auto& R = PostFxResources;
    const UINT w = (std::max)(1u, UINT(width) / 2), h = (std::max)(1u, UINT(height) / 2);
    static uint32_t uses = 0;
    ++uses;
    auto* slot = &R.CloudReflectionHalf[0];
    for (auto& target : R.CloudReflectionHalf)
    {
        if (target.surf && target.width == w && target.height == h)
        {
            target.used = uses;
            return &target;
        }
        if (!target.surf || (slot->surf && uses - target.used > uses - slot->used))
            slot = &target;
    }
    if (PassTargetCoolingDown(R.cloudHalfRetryStart))
        return nullptr;
    SAFE_RELEASE(slot->surf);
    SAFE_RELEASE(slot->tex);
    *slot = {};
    if (!CreatePassTarget(device, w, h, slot->tex, slot->surf))
    {
        R.cloudHalfRetryStart = PassTargetFailureTime();
        return nullptr;
    }
    R.cloudHalfRetryStart = 0;
    slot->width = w;
    slot->height = h;
    slot->used = uses;
    return slot;
}

export void ReleaseRayCloudMap()
{
    auto& R = PostFxResources;
    if (R.RayCloudTex && R.SSREffect && R.SSREffectHandles.RayCloudTex2D)
        R.SSREffect->SetTexture(R.SSREffectHandles.RayCloudTex2D, nullptr);
    SAFE_RELEASE(R.RayCloudSurf);
    SAFE_RELEASE(R.RayCloudTex);
    R.nRayCloudFrame = R.rayCloudSize = R.rayCloudRequest = 0;
    R.rayCloudFullUpdates = R.rayCloudTileUpdates = R.rayCloudRetryStart = 0;
}

export void ReleaseHalfCloudMaps()
{
    auto& R = PostFxResources;
    for (auto& target : R.CloudReflectionHalf)
    {
        if (!target.surf && !target.tex) continue;
        SAFE_RELEASE(target.surf);
        SAFE_RELEASE(target.tex);
        target = {};
    }
    R.cloudHalfRetryStart = 0;
}

// Only retry a larger map on a settings change or device reset.
static bool EnsureRayCloudMap(IDirect3DDevice9* device)
{
    auto& R = PostFxResources;
    const UINT desired = !R.fineReflections ? 512u : R.bCarCloudReflectionsHalfRes ? 768u : 1536u;
    if (R.rayCloudRequest == desired)
    {
        if (R.RayCloudSurf) return true;
        if (PassTargetCoolingDown(R.rayCloudRetryStart)) return false;
    }

    ReleaseRayCloudMap();
    R.rayCloudRequest = desired;
    for (UINT candidate : { 1536u, 1024u, 768u, 512u })
    {
        if (candidate <= desired && CreatePassTarget(device, candidate, candidate, R.RayCloudTex, R.RayCloudSurf))
        {
            R.rayCloudSize = candidate;
            R.rayCloudRetryStart = 0;
            return true;
        }
    }
    R.rayCloudRetryStart = PassTargetFailureTime();
    return false;
}

// Blends the volumetric clouds (Clouds.fx) into the lit scene, from the fog pass before it reads
// the scene; with reflection, into the reflection map's target right after its sky
// (DrawSkyReflection), at full size, on the sky only by the depth test, at the brightness of
// that simpler sky. Leaves the device as it found it.
export void RenderVolumetricClouds(IDirect3DDevice9* pDevice, IDirect3DBaseTexture9* sceneBase, bool reflection = false,
                                   int reflectionSection = kProfCloudReflectionMap)
{
    static const CpuScopes::Id kCpuScope("Clouds.Render");
    CpuScopes::Scope cpuScope(kCpuScope);
    ProfilerScope timedAll(pDevice, reflection ? kProfCloudReflection : -1);
    ProfilerScope timed(pDevice, reflection ? reflectionSection : kProfClouds);
    auto& R = PostFxResources;
    // DrawSkyReflection has replaced the old map, even if this cloud
    // pass fails. DrawSkyReflection bypasses us on dropped updates.
    if (reflection && reflectionSection == kProfCloudReflectionMap) R.carCloudFrame = 0;
    auto status = [&](const char* why) { (reflection ? R.szCloudsReflectionStatus : R.szCloudsStatus) = why; };
    auto& clouds = R.screenClouds;
    const bool enabled = R.VolumetricCloudsEnabled();
    const bool reflectClouds = enabled && R.CloudsEffect && R.bVolumetricCloudsReflections &&
        R.fVolumetricCloudsReflectionBrightness > 0.0f;
    // Build the hemisphere for opaque DXR resolves. The exterior reflection
    // map can also reuse it while the camera remains nearby.
    const bool wantRayClouds = !reflection && reflectClouds && R.RTReflectionsEnabled() &&
        R.SSREffect && R.fSSRIntensity > 0.0f && Upscaler::IsAvailable(Upscaler::Backend::Native);
    bool rayClouds = wantRayClouds && R.fGameReflectionScale > 0.0f;
    // Drop unused maps in the main fog pass, after SSR has finished reading
    // them. Keep them across short gaps, nightfall and dynamic resizes.
    if (!reflection)
    {
        if ((!enabled || !R.CloudsEffect) && (clouds.width || clouds.failedAt))
        {
            clouds.Release();
            R.nCloudAccumFrame = 0;
        }
        if (!wantRayClouds && R.rayCloudRequest)
            ReleaseRayCloudMap();
        if (!reflectClouds || (!R.bVolumetricCloudsReflectionsHalfRes && !R.bCarCloudReflectionsHalfRes))
            ReleaseHalfCloudMaps();
    }
    if (!enabled)
        return status("off in the ini");
    if (!R.CloudsEffect)
        return status("no effect");
    if (!R.bCloudParamsRegistered)
        return status("cloud parameters not registered");
    if (!sceneBase && !reflection)
        return status("no scene texture");
    if (reflection && !R.bVolumetricCloudsReflections)
        return status("VolumetricCloudsReflections 0");
    if (reflection && !(R.fVolumetricCloudsReflectionBrightness > 0.0f))
        return status("cloud reflection brightness is zero");
    // At night cloud reflections showed nothing for some 2.6 GPU milliseconds. The sun-shadow cutoff
    // is higher than the horizon, however, and also hid brightly lit clouds at sunrise and sunset.
    if ((reflection || rayClouds) && !R.bVolumetricCloudsReflectionsAtNight)
    {
        const float elevation = RenderSkip::SunElevation();
        if (std::isnan(elevation) ? RenderSkip::SunIsLow() : elevation < -6.0f)
        {
            if (reflection)
                return status("night, VolumetricCloudsReflectionsAtNight 0");
            rayClouds = false;
        }
    }
    if (!reflection && (!R.mDepthRT || !R.mDepthRT->mD3DTexture))
        return status("no depth texture");
    rage::grcViewport* vp = rage::GetCurrentViewport();
    if (!vp)
        return status("no viewport");

    // Until the sky has been drawn once its exposure reads zero.
    const float skyExposure = rage::grmShaderInfo::getShaderParamData(R.CloudExposureIdx)[0];
    float exposure = skyExposure * R.fVolumetricCloudsBrightness;
    if (exposure <= 0.0f)
        return status("HDRExposure of the sky reads zero");
    if (reflection) exposure *= R.fVolumetricCloudsReflectionBrightness;
    auto coverage = R.CloudNoiseTex();
    if (!coverage)
        return status("no coverage texture");
    auto detail = R.CloudDetailTex();
    if (!detail)
        return status("no detail texture");

    auto* real = RealDevice(pDevice);
    IDirect3DSurface9* sceneSurface = nullptr;
    if (reflection)
        real->GetRenderTarget(0, &sceneSurface);
    else
    {
        IDirect3DTexture9* scene = nullptr;
        if (FAILED(sceneBase->QueryInterface(__uuidof(IDirect3DTexture9), reinterpret_cast<void**>(&scene))) || !scene)
            return status("the scene is no 2D texture");
        scene->GetSurfaceLevel(0, &sceneSurface);
        scene->Release();
    }
    if (!sceneSurface)
        return status("no scene surface");
    D3DSURFACE_DESC desc = {};
    auto fail = [&](const char* reason) {
        SAFE_RELEASE(sceneSurface);
        status(reason);
    };
    if (FAILED(sceneSurface->GetDesc(&desc)) || !desc.Width || !desc.Height)
        return fail("invalid scene surface");
    float width = float(desc.Width), height = float(desc.Height);
    // A reflection is drawn through its own viewport, which may be a part of its target (a map
    // drawn in parts, as two halves of one texture): the clouds go into that part only, the
    // rays from its own corner. Insisting on the whole target left the water with no clouds.
    float originX = 0.0f, originY = 0.0f;
    if (reflection)
    {
        D3DVIEWPORT9 current = {};
        real->GetViewport(&current);
        R.CloudReflectionViewport = current;
        R.CloudReflectionTarget[0] = desc.Width;
        R.CloudReflectionTarget[1] = desc.Height;
        if (current.Width == 0 || current.Height == 0 || current.X + current.Width > desc.Width || current.Y + current.Height > desc.Height)
            return fail("viewport outside its target");
        originX = float(current.X);
        originY = float(current.Y);
        width = float(current.Width);
        height = float(current.Height);
    }
    status("draw failed");

    ID3DXEffect* effect = R.CloudsEffect;
    const auto& handles = R.CloudHandles;
    const D3DXMATRIX& viewInv = *(const D3DXMATRIX*)vp->mViewInverseMatrix;
    GtaIV::ExteriorHemisphere hemisphere;
    const bool paraboloid = reflection && reflectionSection == kProfCloudReflectionMap &&
        !R.bInteriorScene && width == height && hemisphere.Read(viewInv.m);

    // Exterior maps use RayClouds (coverage, detail and sky brightness).
    // Planar maps also need a null scene depth, and the half-size pass uses s4.
    const bool halfReflection = paraboloid ? R.bCarCloudReflectionsHalfRes : R.bVolumetricCloudsReflectionsHalfRes;
    constexpr DWORD cloudInputs = (1u << 1) | (1u << 2) | (1u << 7);
    // A render-scale change can retire the scene history without touching
    // the world map. Validate the eye from the pass that wrote the map.
    const bool reuse = paraboloid && desc.Format == D3DFMT_A16B16G16R16F && R.fineReflections && R.RTReflectionsEnabled() &&
        R.RayCloudTex && R.nRayCloudFrame &&
        (R.nRayCloudFrame == FrameHistory::Frame() || FrameHistory::CanReproject(R.nRayCloudFrame)) &&
        hemisphere.NearEye(R.rayCloudEye);
    SavedVertexInput savedVertexInput(pDevice);
    SavedShaders shaders(pDevice);
    SavedFullscreenConstants constants(pDevice);
    // Capture the march inputs only if we actually march. Restore them
    // after the render targets, which may alias the scratch textures.
    std::optional<SavedSamplerRange<0, 11>> samplers;
    SavedFrameTargets targets(real);
    AppliedRenderStates states(real, kCloudRenderStates);
    // Keep the reflection depth test so the quad only draws over sky.
    if (!savedVertexInput || !shaders.saved || !constants.saved || !states || !targets.DetachSecondary(reflection) ||
        (reflection && FAILED(real->SetRenderState(D3DRS_ZENABLE, D3DZB_TRUE))) ||
        FAILED(pDevice->SetFVF(kScreenVertexFVF)))
        return fail("cloud state setup failed");
    const float quadZ = reflection ? 1.0f : 0.0f;
    if (reuse)
    {
        // The game already bound the exterior viewport and depth buffer.
        // Rotate the quad into the DXR map instead of marching this sky again.
        auto quad = ScreenQuad::Rect(originX, originY, width, height, quadZ);
        for (auto& vertex : quad.vertices)
            hemisphere.WorldUV(vertex.u, vertex.v);
        const FixedSampler inputs[] = { {R.RayCloudTex, D3DTEXF_LINEAR} };
        SavedSamplerRange<4, 1> projection(pDevice);
        if (projection.saved && SUCCEEDED(effect->SetFloat(handles.fRayCloudBrightness,
                R.fVolumetricCloudsReflectionBrightness)) &&
            DrawFixedSamplerPass<4>(pDevice, effect, handles.techRayCloudComposite, inputs, quad))
        {
            ++R.carCloudReuses;
            R.carCloudFrame = FrameHistory::Frame();
            status("reused DXR hemisphere");
            SAFE_RELEASE(sceneSurface);
            return;
        }
    }

    // gta_atmoscatt_clouds colours its clouds CloudColor, brightened by CloudInscatteringRange
    // towards the sun, less the cloud's own shadow, plus SunsetColor where the sun lights them.
    // TopCloudColor belongs to its separate high layer and tinted these clouds cyan.
    const auto& cloudColour = rage::grmShaderInfo::getShaderParamData(R.CloudColorIdx);
    const auto& sunsetColour = rage::grmShaderInfo::getShaderParamData(R.SunsetColorIdx);
    const float inscattering = rage::grmShaderInfo::getShaderParamData(R.CloudInscatteringIdx)[0];
    const auto& sunDirection = rage::grmShaderInfo::getShaderParamData(R.CloudSunDirectionIdx);
    // Both scene march and composite read the full-size D3D9 depth grid.
    // The reflection viewport has its own projection and no scene history.
    const auto& viewportProjection = *(const D3DMATRIX*)vp->mProjectionMatrix;
    const auto proj = reflection ? viewportProjection : TextureProjection(viewportProjection);
    effect->SetFloat(handles.fNearPlane, vp->mNearClip);
    effect->SetFloat(handles.fLogDepthRange, FrameHistory::LogDepthRange(vp->mNearClip, vp->mFarClip));

    // The floating-point exterior sky already carries HDR exposure. Keep
    // the original timecycle units on the other reflection map targets.
    if (reflection && reflectionSection == kProfCloudReflectionMap &&
        !(paraboloid && desc.Format == D3DFMT_A16B16G16R16F))
        exposure = R.fVolumetricCloudsBrightness * R.fVolumetricCloudsReflectionBrightness;

    // The sky's SunDirection is y up; the world is z up.
    D3DXVECTOR4 sun(sunDirection[0], -sunDirection[2], sunDirection[1], 0.0f);
    const float sunLength = std::sqrt(sun.x * sun.x + sun.y * sun.y + sun.z * sun.z);
    if (sunLength <= 0.0f)
        return fail("SunDirection of the sky reads zero");
    sun /= sunLength;
    const D3DXVECTOR4 skySun = sun;
    // Below the horizon the sun hands the clouds over to the moon. The sun still lights their
    // bellies a little way below it, at dusk; then its light fades out, and the moon's fades in
    // from the same zero, so the light never jumps from one to the other at full strength.
    // MoonPosition is the direction to the moon, y up like SunDirection.
    float lightStrength = 1.0f;
    bool moonlit = false;
    {
        auto smoothstep = [](float a, float b, float x) { const float t = std::clamp((x - a) / (b - a), 0.0f, 1.0f); return t * t * (3.0f - 2.0f * t); };
        const float day = smoothstep(-0.15f, -0.05f, sun.z);
        const auto& moonPosition = rage::grmShaderInfo::getShaderParamData(R.CloudMoonPositionIdx);
        D3DXVECTOR4 moon(moonPosition[0], -moonPosition[2], moonPosition[1], 0.0f);
        const float moonLength = std::sqrt(moon.x * moon.x + moon.y * moon.y + moon.z * moon.z);
        moon.x *= R.CloudSkyAxisSign[0];
        moon.y *= R.CloudSkyAxisSign[1];
        if (day >= 0.5f || moonLength <= 0.0f)
            lightStrength = day >= 0.5f ? day * 2.0f - 1.0f : 0.0f;
        else
        {
            moon /= moonLength;
            sun = moon;
            moonlit = true;
            lightStrength = (1.0f - day * 2.0f) * smoothstep(0.0f, 0.1f, moon.z) * R.fVolumetricCloudsMoonlight;
        }
    }

    const auto* eye = paraboloid ? hemisphere.origin : viewInv.m[3];
    D3DXVECTOR4 toView[3];
    WorldToViewRows(vp, toView);
    const D3DXVECTOR4 worldX(toView[0].x, toView[1].x, toView[2].x, eye[0]);
    const D3DXVECTOR4 worldY(toView[0].y, toView[1].y, toView[2].y, eye[1]);
    const D3DXVECTOR4 worldZ(toView[0].z, toView[1].z, toView[2].z, eye[2]);
    effect->SetVector(handles.vec4WorldX, &worldX);
    effect->SetVector(handles.vec4WorldY, &worldY);
    effect->SetVector(handles.vec4WorldZ, &worldZ);

    if (!reflection)
        std::memcpy(R.CloudLastSkySun, &sun.x, sizeof(R.CloudLastSkySun));
    // By day the game's own directional light, taken in the lighting phase of this frame or the
    // last: the sky's SunDirection, remapped from its y up space, lit the clouds from the
    // mirror image of the sun across the sky, their far sides lit and the near ones dark.
    const bool gameLight = !moonlit && R.nCloudLightFrame && FrameHistory::Frame() - R.nCloudLightFrame <= 2 && R.CloudLightDir[2] > 0.0f;
    if (gameLight)
    {
        // Learn the sky's axis signs while both directions are clear of the zenith.
        for (int axis = 0; axis < 2; ++axis)
        {
            const float skyAxis = (&sun.x)[axis], gameAxis = R.CloudLightDir[axis];
            if (std::fabs(skyAxis) > 0.2f && std::fabs(gameAxis) > 0.2f)
                R.CloudSkyAxisSign[axis] = (skyAxis > 0.0f) == (gameAxis > 0.0f) ? 1.0f : -1.0f;
        }
        // Its way round, at the height of the sun the sky draws: the game holds its light high, at 30
        // degrees with the sky's sun on the horizon at 20:00, and the clouds of a sunset were lit, and
        // took the sun's colour, as at midday.
        const float flat = std::sqrt(R.CloudLightDir[0] * R.CloudLightDir[0] + R.CloudLightDir[1] * R.CloudLightDir[1]);
        const float across = std::sqrt((std::max)(0.0f, 1.0f - skySun.z * skySun.z));
        sun = flat > 1e-3f ? D3DXVECTOR4(R.CloudLightDir[0] / flat * across, R.CloudLightDir[1] / flat * across, skySun.z, 0.0f)
                           : D3DXVECTOR4(R.CloudLightDir[0], R.CloudLightDir[1], R.CloudLightDir[2], 0.0f);
    }
    if (!reflection)
        std::memcpy(R.CloudLastUsedSun, &sun.x, sizeof(R.CloudLastUsedSun));
    // The sun the physical sky's table was drawn about, in the world: the game's light's way round at the sky sun's
    // height by day, else the sky's sun with the axis signs learnt from it.
    const D3DXVECTOR4 tableSun = gameLight ? sun : D3DXVECTOR4(skySun.x * R.CloudSkyAxisSign[0], skySun.y * R.CloudSkyAxisSign[1], skySun.z, 0.0f);
    // How much of their light the clouds take from the physical sky (pbrsky.ixx), as much as the sky took of it.
    const float pbrShare = PbrSkyShare();
    // VolumetricCloudsDebug 15: the sun straight overhead, to test the sun's direction.
    if (R.VolumetricCloudsDebug() == 15)
        sun = D3DXVECTOR4(0.0f, 0.0f, 1.0f, 0.0f);
    effect->SetFloatArray(handles.vec3SunDir, &sun.x, 3);
    float litColour[3], shadeColour[3], sunsetLit[3];
    for (int i = 0; i < 3; ++i)
    {
        litColour[i] = cloudColour[i] * R.kCloudLitGain * exposure;
        shadeColour[i] = cloudColour[i] * R.fVolumetricCloudsShade * exposure;
        sunsetLit[i] = sunsetColour[i] * exposure;
    }
    // Matched to the sky in the scene behind them, while the march has targets of its own to draw
    // into and can read the scene; the reflections keep the game's cloud colour.
    bool multiPass = false;
    if (!reflection)
    {
        const UINT divisor = R.bVolumetricCloudsHalfRes ? 2u : 1u;
        const UINT w = (std::max)(1u, desc.Width / divisor);
        const UINT h = (std::max)(1u, desc.Height / divisor);
        if (clouds.width != w || clouds.height != h) R.nCloudAccumFrame = 0;
        multiPass = EnsurePassTargets(pDevice, clouds, w, h);
    }
    const DWORD slots = multiPass ? ~0u : cloudInputs | (paraboloid ? 0u : 1u) |
        (reflection && halfReflection ? 1u << 4 : 0u);
    if (!samplers.emplace(pDevice, slots, 1u << 2).saved)
        return fail("cloud sampler capture failed");
    const bool canReadScene = multiPass && R.CloudSkyRefSurf;
    // The shaded side is lit by the sky above it rather than the sun: it takes the sky's hue at its
    // own brightness, by VolumetricCloudsSkyLight, and the sunlit side some of it too. The hue of
    // the sky on screen (CloudsSkyRef, in Clouds.fx), the reflections that of the frame before:
    // the game's SkyColor stays bluish under a pink evening sky, and the clouds came out white
    // against it. SkyColor's hue only while there is no sky colour of a recent frame.
    // The lit side's share of it goes with the physical sky's share: under its blue the sunlit sides
    // came out a grey blue. They take the sun's colour, the sky lights only the shade.
    const float litSkyHue = 0.4f * (1.0f - pbrShare);
    const bool skyRefRecent = R.CloudSkyRefTex && R.nCloudSkyRefFrame && FrameHistory::Frame() - R.nCloudSkyRefFrame <= 2;
    {
        const float skyHue[3] = { skyRefRecent ? R.fVolumetricCloudsSkyLight : 0.0f, skyRefRecent ? litSkyHue : 0.0f,
                                  R.fVolumetricCloudsSaturation };
        effect->SetFloatArray(handles.vec3SkyHue, skyHue, 3);
    }
    auto luminance = [](const float* rgb) {
        return 0.2126f * rgb[0] + 0.7152f * rgb[1] + 0.0722f * rgb[2];
    };
    if (!skyRefRecent)
    {
        const auto& skyColour = rage::grmShaderInfo::getShaderParamData(R.CloudSkyColorIdx);
        const float skyLuma = luminance(skyColour.data());
        if (skyLuma > 1e-4f)
        {
            const float shadeLuma = luminance(shadeColour);
            const float litLuma = luminance(litColour);
            for (int i = 0; i < 3; ++i)
            {
                const float hue = (std::max)(skyColour[i], 0.0f) / skyLuma;
                shadeColour[i] += (hue * shadeLuma - shadeColour[i]) * R.fVolumetricCloudsSkyLight;
                litColour[i] += (hue * litLuma - litColour[i]) * litSkyHue;
            }
        }
    }
    // VolumetricCloudsSaturation, about each colour's luma.
    for (float* colour : { litColour, shadeColour, sunsetLit })
    {
        const float luma = luminance(colour);
        for (int i = 0; i < 3; ++i)
            colour[i] = (std::max)(luma + (colour[i] - luma) * R.fVolumetricCloudsSaturation, 0.0f);
    }
    // The ceiling the brightest cloud rolls off towards: room above the silver lining's peak for
    // the glow next to the sun. gta_atmoscatt_clouds clamps the sky and its clouds to
    // HDRExposureClamp unless FusionFix's volumetric fog or SkyHDR is on, and past that clamp our
    // clouds turned white while the sky around them stayed at it, so then the ceiling is the
    // clamp.
    static auto volumetricFog = FusionFixSettings.GetRef("PREF_VOLUMETRICFOG");
    const auto& clamp = rage::grmShaderInfo::getShaderParamData(R.CloudExposureClampIdx);
    const float clampMin = (std::min)({ clamp[0], clamp[1], clamp[2] });
    const bool clamped = !(volumetricFog && volumetricFog->get()) && !bSkyHDR && clampMin > 0.0f;
    float ceiling = 0.0f;
    {
        const float brightest = (std::max)({ litColour[0], litColour[1], litColour[2] });
        // Matched to the sky the lit side is VolumetricCloudsSkyMatch times its brightness, and the
        // rims and the glow next to the sun roll off below three times that.
        ceiling = brightest * (R.fVolumetricCloudsSkyMatch > 0.0f ? 3.0f : (1.0f + inscattering) * 1.5f);
        if (!reflection && clamped)
            ceiling = (std::min)(ceiling, clampMin);
        ceiling = (std::max)(ceiling, 1e-3f);
        if (!reflection)
        {
            std::memcpy(R.CloudLastLit, litColour, sizeof(litColour));
            std::memcpy(R.CloudLastShade, shadeColour, sizeof(shadeColour));
            std::memcpy(R.CloudLastClamp, clamp.data(), sizeof(R.CloudLastClamp));
            R.CloudLastCeiling = ceiling;
            R.CloudLastLightStrength = lightStrength;
            R.bCloudLastMoonlit = moonlit;
        }
    }
    effect->SetFloatArray(handles.vec3LitColour, litColour, 3);
    effect->SetFloatArray(handles.vec3ShadeColour, shadeColour, 3);
    effect->SetFloatArray(handles.vec3SunsetColour, sunsetLit, 3);
    effect->SetFloat(handles.fSilver, inscattering);
    effect->SetFloat(handles.fCeiling, ceiling);
    {
        const float litLuma = luminance(litColour);
        // Under the physical sky twice as bright against it, by its share: matched to its whole dome, a darker
        // blue than the timecycle's teal on screen, the clouds at twice its brightness came out grey on it.
        const float skyMatch = R.fVolumetricCloudsSkyMatch * R.Cloud.skyMatch * (1.0f + pbrShare);
        effect->SetFloat(handles.fSkyMatch, canReadScene && litLuma > 1e-4f ? skyMatch / litLuma : 0.0f);
    }
    effect->SetFloat(handles.fLightStrength, lightStrength);
    // How high the sun (or the moon) stands: 0 up to 5 degrees, 1 from 35 up. With it low, the clouds
    // towards it are lit from behind: their bodies darker than the sky, down to 0.3 of their light
    // straight towards it, and the glow of their edges three times as strong. Through the day
    // nothing changes; nor across the sky from a low sun, where the clouds face its light. The
    // least of the light inside them stays: lowered with the sun, it darkened the sides the sun
    // lights too, grey where they should take its colour.
    effect->SetFloat(handles.fMinLight, R.fVolumetricCloudsMinLight);
    {
        // The octaves of the light scattered many times: four at a fifth of the extinction each, or three at half.
        const D3DXVECTOR4 extinction = R.bVolumetricCloudsScatterTail ? D3DXVECTOR4(1.0f, 0.2f, 0.04f, 0.008f) : D3DXVECTOR4(1.0f, 0.5f, 0.25f, 0.0f);
        const D3DXVECTOR4 weight = R.bVolumetricCloudsScatterTail ? D3DXVECTOR4(1.0f, 0.5f, 0.25f, 0.125f) / 1.875f : D3DXVECTOR4(1.0f, 0.5f, 0.25f, 0.0f) / 1.75f;
        effect->SetVector(handles.vec4ScatterExtinction, &extinction);
        effect->SetVector(handles.vec4ScatterWeight, &weight);
    }
    effect->SetFloat(handles.fLightJitter, R.bVolumetricCloudsLightJitter ? 1.0f : 0.0f);
    {
        const float lowSun = std::clamp((sun.z - 0.0872f) / (0.5736f - 0.0872f), 0.0f, 1.0f);
        const float day = lowSun * lowSun * (3.0f - 2.0f * lowSun);
        effect->SetFloat(handles.fBacklight, 0.3f + 0.7f * day);
        effect->SetFloat(handles.fGlowBoost, 1.0f + 2.0f * (1.0f - day));
    }
    effect->SetFloat(handles.fMottle, R.fVolumetricCloudsMottle);
    effect->SetFloat(handles.fDetailFlow, R.fVolumetricCloudsDetailFlow);
    // The sun's hue at brightness 1 (Rec. 709 luma), each channel kept within 0 to 2, mixed
    // towards white by VolumetricCloudsSunTint. The moon's is a cool white. With the physical sky,
    // the sunlight that gets through its air to the middle of the layer, by its share.
    {
        static const float moonColour[3] = { 0.85f, 0.95f, 1.2f };
        const float* sunColour = moonlit ? moonColour : rage::grmShaderInfo::getShaderParamData(R.CloudSunColorIdx).data();
        const float luma = luminance(sunColour);
        float hue[3] = { 1.0f, 1.0f, 1.0f };
        if (luma > 1e-4f)
            for (int i = 0; i < 3; ++i)
                hue[i] = std::clamp(sunColour[i] / luma, 0.0f, 2.0f);
        float pbrHue[3];
        if (!moonlit && pbrShare > 0.0f && PbrSkySunHue((R.Cloud.base + 0.5f * R.Cloud.thickness) / 1000.0f, sun.z, pbrHue))
            for (int i = 0; i < 3; ++i)
                hue[i] += (pbrHue[i] - hue[i]) * pbrShare;
        // Under the physical sky most of the air's colour: at the game's 0.3 a sunset's clouds took
        // a pale peach for its orange.
        const float sunTint = R.fVolumetricCloudsSunTint + (0.7f - R.fVolumetricCloudsSunTint) * pbrShare;
        float tint[3];
        for (int i = 0; i < 3; ++i)
            tint[i] = 1.0f + (hue[i] - 1.0f) * sunTint;
        effect->SetFloatArray(handles.vec3SunTint, tint, 3);
        // The glow is the sunlight straight through the cloud's edges: it takes the sun's hue
        // whole, gold in the evening, whatever VolumetricCloudsSunTint does to the lit sides.
        float glow[3];
        for (int i = 0; i < 3; ++i)
            glow[i] = litColour[i] * hue[i];
        effect->SetFloatArray(handles.vec3GlowColour, glow, 3);
        if (!reflection)
            std::memcpy(R.CloudLastSunHue, hue, sizeof(hue));
    }
    // The physical sky's SkyView table (s10) on screen: times HDRSunExposure as the sky takes it and the exposure, held
    // to the sky's clamp where the sky is. CloudsSkyRef takes the sky's colour from it, and CloudsLight the sky the
    // haze fades distant cloud into, each by the share.
    {
        const float units = PbrSkySunExposure() * skyExposure;
        const bool tableUsed = !reflection && pbrShare > 0.0f && units > 0.0f && R.SkyViewTex;
        const D3DXVECTOR4 skyTable(tableUsed ? pbrShare : 0.0f, units, 0.0f, 0.0f);
        effect->SetVector(handles.vec4SkyTable, &skyTable);
        const float tableClamp[3] = { clamped ? clamp[0] : 1e6f, clamped ? clamp[1] : 1e6f, clamped ? clamp[2] : 1e6f };
        effect->SetFloatArray(handles.vec3SkyTableClamp, tableClamp, 3);
        effect->SetFloatArray(handles.vec3TableSun, &tableSun.x, 3);
        if (!reflection)
        {
            R.CloudLastPbrShare = skyTable.x;
            R.CloudLastSkyUnits = units;
            R.rayTableFrame = FrameHistory::Frame();
            R.rayTableSun[0] = tableSun.x;
            R.rayTableSun[1] = tableSun.y;
            std::memcpy(R.rayTableClamp,tableClamp,sizeof(tableClamp));
        }
    }
    const D3DXVECTOR4 layer(R.Cloud.base, R.Cloud.thickness, 1.0f / R.fCloudShadowsScale, R.Cloud.coverage);
    effect->SetVector(handles.vec4Layer, &layer);
    // The detail drifts with the wind too, half as fast, so the billows change as they go.
    const D3DXVECTOR4 wind(R.fCloudWindX, R.fCloudWindY, float(std::fmod(R.fCloudDetailDrift * 0.93, 1.0)),
                           float(std::fmod(R.fCloudDetailDrift * 0.37, 1.0)));
    effect->SetVector(handles.vec4Wind, &wind);
    const D3DXVECTOR4 shape(R.fVolumetricCloudsDensity * R.Cloud.density, 1.0f / R.fVolumetricCloudsDetailScale,
                            (std::min)(R.fVolumetricCloudsDetail * R.Cloud.detail, 1.5f),
                            R.fVolumetricCloudsHaze * (1.0f - 0.6f * R.Cloud.stratus));
    effect->SetVector(handles.vec4Shape, &shape);
    effect->SetFloat(handles.fStratus, R.Cloud.stratus);
    // The density's soft compressor, d (1 + k) / (1 + k d), its k from the base to the top: 3 to 12,
    // or 1 to 3 where the weather wants smoky edges.
    {
        const float compress[2] = { 3.0f - 2.0f * R.Cloud.softness, 12.0f - 9.0f * R.Cloud.softness };
        effect->SetFloatArray(handles.vec2Compress, compress, 2);
    }
    effect->SetFloat(handles.fEvolution, float(std::fmod(R.fCloudEvolution, 1.0)));
    effect->SetFloat(handles.fTranslucency, (std::min)(R.fVolumetricCloudsTranslucency * R.Cloud.translucency, 0.9f));
    effect->SetFloat(handles.fLightAbsorption, R.fVolumetricCloudsAbsorption * R.Cloud.absorption);
    effect->SetFloat(handles.fGlow, R.Cloud.glow);
    effect->SetFloat(handles.fSunPower, R.Cloud.sunPower);
    effect->SetFloat(handles.fBaseRound, R.Cloud.baseRound);
    // How far the billows are swept along the coarse noise at the tops, in their own size: more
    // in the wind. Up to 3 in a strong wind they drew out into parallel brush strokes.
    effect->SetFloat(handles.fCurl, std::clamp(0.8f + 0.4f * R.Cloud.wind, 1.0f, 1.8f));
    // The wind's shear: a heap's top lies up to 120 m downwind of its base at the weather's
    // wind, at most 200 m; at 200 m, up to 300, the tops trailed off in streaks. The wind carries the map along (0.93, 0.37), so the clouds drift the
    // other way and their tops lean that way.
    {
        const float lean = (std::min)(120.0f * R.Cloud.wind, 200.0f) / R.fCloudShadowsScale;
        const float shear[2] = { 0.9293f * lean, 0.3697f * lean };
        effect->SetFloatArray(handles.vec2Shear, shear, 2);
    }
    if (multiPass)
    {
        effect->SetFloat(handles.fDebug, float(R.VolumetricCloudsDebug()));
        // The golden ratio shifts the scene march between temporal samples.
        effect->SetFloat(handles.fFrameJitter, static_cast<float>(std::fmod(FrameHistory::Frame() * 0.6180339887, 1.0)));
        effect->SetFloat(handles.fFrameShift, 5.588238f * float(FrameHistory::Frame() % 64));
    }
    // The outline wanders by up to 150 metres.
    effect->SetFloat(handles.fWarp, 150.0f / R.fCloudShadowsScale);
    // The outline's bulges by billows, VolumetricCloudsLumps either way.
    effect->SetFloat(handles.fLump, 2.0f * R.fVolumetricCloudsLumps / R.fCloudShadowsScale);
    const D3DXVECTOR4 morph(R.CloudMorphPhase(), R.kCloudMorphReach / R.fCloudShadowsScale, R.kCloudWeatherScale, R.kCloudWeatherReach);
    effect->SetVector(handles.vec4Morph, &morph);
    effect->SetFloat(handles.fEffectPressure, RenderScale::EffectPressure());
    effect->SetFloat(handles.fMaxDistance, R.fVolumetricCloudsMaxDistance);

    const float halfWidth = multiPass ? float(clouds.width) : width;
    const float halfHeight = multiPass ? float(clouds.height) : height;
    const float depthTexel[2] = { 1.0f / width, 1.0f / height };
    effect->SetFloatArray(handles.vec2DepthTexel, depthTexel, 2);

    // The fourth components carry camera motion and the wrapped coverage offset in metres.
    const bool history = multiPass && FrameHistory::CanReproject(R.nCloudAccumFrame);
    if (history)
    {
        // The accumulated image came from the previous jittered rays.
        // Convert those directions to texture centres on that frame's grid.
        const auto& previous = FrameHistory::Previous();
        auto m = previous.ViewProjection;
        GtaIV::D3D9Raster(previous.Width, previous.Height).ProjectDirections(m.m);
        auto drift = [&](float offset) { return (offset - std::round(offset)) * R.fCloudShadowsScale; };
        const D3DXVECTOR4 prevX(m._11, m._21, m._31, worldX.w - R.cloudHistoryEye[0] + drift(wind.x - R.cloudHistoryWind[0]));
        const D3DXVECTOR4 prevY(m._12, m._22, m._32, worldY.w - R.cloudHistoryEye[1] + drift(wind.y - R.cloudHistoryWind[1]));
        const D3DXVECTOR4 prevW(m._14, m._24, m._34, worldZ.w - R.cloudHistoryEye[2]);
        effect->SetVector(handles.vec4PrevX, &prevX);
        effect->SetVector(handles.vec4PrevY, &prevY);
        effect->SetVector(handles.vec4PrevW, &prevW);
        // A sixth of each frame: with the march's offset moving on every frame, its noise
        // averages out over about a dozen frames.
        const float historyInfo[] = { 0.15f, 1.0f / halfWidth, 1.0f / halfHeight };
        effect->SetFloatArray(handles.vec3History, historyInfo, 3);
    }

    // Clouds.fx only declares fixed sampler registers. All passes share
    // the same filtering and read linear data, including the noise volumes.
    for (DWORD slot = 0; slot < 11; ++slot)
    {
        if (!(slots & (1u << slot))) continue;
        const auto address = slot == 1 || slot == 2 ? D3DTADDRESS_WRAP : D3DTADDRESS_CLAMP;
        const auto filter = slot != 0 && slot != 3 && slot != 8 && slot != 9 ? D3DTEXF_LINEAR : D3DTEXF_POINT;
        if (!SetDataSamplerStates(pDevice, slot, filter, address, slot == 1 ? D3DTEXF_LINEAR : D3DTEXF_NONE) ||
            (slot == 2 && !SetSamplerStateBoth(pDevice, slot, D3DSAMP_ADDRESSW, address)))
            return fail("cloud sampler setup failed");
    }

    IDirect3DTexture9* reflectionHalf = nullptr;    // while CloudsUpscale lays it over the reflection
    // After lighting, only the second march texture is still needed for
    // reprojection. Resolve into the first, keeping the previous frame intact.
    auto& [previousClouds, sums, geometry, lit] = clouds.targets;
    auto& output = history ? sums : lit;
    GtaIV::RayCloudUpdate update{};
    GtaIV::RayCloudUpdate::Axis rayU{}, rayV{};
    auto bindTextures = [&](D3DXHANDLE technique)
    {
        // Bind just the inputs read by this entry point in Clouds.fx. Each
        // intermediate is written before its first read in this sequence.
        if (technique == handles.techCloudsUpscale)
            return SetTextureBoth(pDevice, 4, reflectionHalf);
        auto depth = [&] { return SetTextureBoth(pDevice, 0, reflection ? nullptr : R.mDepthRT->mD3DTexture); };
        auto noise = [&] { return SetTextureBoth(pDevice, 1, coverage) && SetTextureBoth(pDevice, 2, detail); };
        auto sky = [&] { return SetTextureBoth(pDevice, 10, pbrShare > 0.0f && R.SkyViewTex ? R.SkyViewTex->mD3DTexture : nullptr); };
        auto brightness = [&] {
            const bool recent = R.nCloudSkyRefFrame && FrameHistory::Frame() - R.nCloudSkyRefFrame <= 2;
            return SetTextureBoth(pDevice, 7, recent && R.CloudSkyRefTex ? R.CloudSkyRefTex->mD3DTexture : nullptr);
        };
        if (technique == handles.techClouds || technique == handles.techRayClouds)
            return (technique == handles.techRayClouds || depth()) && noise() && brightness();
        if (technique == handles.techCloudsSkyRef)
            return depth() && SetTextureBoth(pDevice, 6, sceneBase) && sky();
        if (technique == handles.techCloudsMarch || technique == handles.techRayCloudMarch)
            return (technique == handles.techRayCloudMarch || depth()) && noise();
        if (technique == handles.techCloudsLight || technique == handles.techRayCloudLight)
            return SetTextureBoth(pDevice, 2, detail) && brightness() && sky() &&
                SetTextureBoth(pDevice, 8, sums.texture) && SetTextureBoth(pDevice, 9, geometry.texture) &&
                (technique == handles.techRayCloudLight || SetTextureBoth(pDevice, 6, sceneBase));
        if (technique == handles.techCloudsResolve)
            return SetTextureBoth(pDevice, 3, lit.texture) && SetTextureBoth(pDevice, 4, previousClouds.texture) &&
                SetTextureBoth(pDevice, 9, geometry.texture);
        return technique == handles.techCloudsComposite && depth() && SetTextureBoth(pDevice, 5, output.texture);
    };
    // The passes are timed apart only in the scene's clouds, not in the reflection map's.
    const auto directClouds = paraboloid ? handles.techRayClouds : handles.techClouds;
    auto drawPass = [&](D3DXHANDLE technique, IDirect3DSurface9* target, float w, float h, bool blend, int profile)
    {
        if (!technique || !target) return false;
        const bool rayTarget = target == R.RayCloudSurf;
        const bool projectHemisphere = paraboloid && technique == handles.techRayClouds;
        const bool marching = technique == handles.techCloudsMarch || technique == handles.techRayCloudMarch;
        const float x0 = target == sceneSurface ? originX : rayTarget ? float(update.x) : 0.f;
        const float y0 = target == sceneSurface ? originY : rayTarget ? float(update.y) : 0.f;
        // The light pass sampled the scene. Unbind it before compositing.
        if (target == sceneSurface && multiPass && !SetTextureBoth(pDevice, 6, nullptr))
            return false;
        if (FAILED(real->SetRenderTarget(0, target)) ||
            (marching && (!geometry.surface || FAILED(real->SetRenderTarget(1, geometry.surface)))))
            return false;
        D3DVIEWPORT9 viewport = { DWORD(x0), DWORD(y0), DWORD(w), DWORD(h), 0.0f, 1.0f };
        if (FAILED(real->SetViewport(&viewport)))
            return false;
        if (FAILED(real->SetRenderState(D3DRS_ALPHABLENDENABLE, blend ? TRUE : FALSE)) ||
            FAILED(real->SetRenderState(D3DRS_COLORWRITEENABLE, blend ? 0x7 : 0xF)))
            return false;
        // Only screen-space marches, lighting, resolve and composite reconstruct
        // a view ray from VPOS. The sky reference has its own projection.
        if (technique == handles.techClouds || technique == handles.techCloudsMarch ||
            technique == handles.techCloudsLight || technique == handles.techCloudsResolve || technique == handles.techCloudsComposite)
        {
            D3DXVECTOR4 info = ProjInfo(proj, w, h);
            info.z -= x0 * info.x;
            info.w -= y0 * info.y;
            if (FAILED(effect->SetVector(handles.vec4ProjInfo, &info)))
                return false;
        }
        ScreenQuad screenQuad = ScreenQuad::Rect(x0, y0, w, h, quadZ);
        // Transform only the cloud march. CloudsUpscale samples the resulting
        // texture in its original target coordinates, with the sky depth test.
        if (projectHemisphere)
        {
            for (auto& vertex : screenQuad.vertices)
                hemisphere.WorldUV(vertex.u, vertex.v);
        }
        else if (technique == handles.techRayCloudLight && (rayU.inset > 0.f || rayV.inset > 0.f))
        {
            for (auto& vertex : screenQuad.vertices)
            {
                vertex.u = rayU.LightUV(vertex.u);
                vertex.v = rayV.LightUV(vertex.v);
            }
        }
        else if (rayTarget && !R.fineReflections)
        {
            for (auto& vertex : screenQuad.vertices)
            {
                vertex.u = (x0 + vertex.u * w) / R.rayCloudSize;
                vertex.v = (y0 + vertex.v * h) / R.rayCloudSize;
            }
        }
        UINT passes = 0;
        if (FAILED(effect->SetTechnique(technique)) ||
            FAILED(effect->Begin(&passes, D3DXFX_DONOTSAVESTATE)))
            return false;
        bool drawn = false;
        if (passes && SUCCEEDED(effect->BeginPass(0)))
        {
            if (SUCCEEDED(effect->CommitChanges()) && bindTextures(technique) &&
                BindEffectConstantsOnly(pDevice, effect))
            {
                ProfilerScope timedPass(pDevice, reflection ? -1 : profile);
                drawn = SUCCEEDED(screenQuad.Draw(pDevice));
            }
            if (FAILED(effect->EndPass())) drawn = false;
        }
        return SUCCEEDED(effect->End()) && drawn;
    };

    if (multiPass)
    {
        // The sky's brightness first, blended into its 1 x 1 target; the march reads it.
        if (R.CloudSkyRefSurf)
        {
            // A cold target used to be cleared and blended with the same
            // measurement 30 times. Write (1 - 0.9^30) of it directly.
            const float weight = skyRefRecent ? 0.1f : 0.95760884f;
            const D3DXVECTOR4 skyRefProj = ProjInfo(proj, 1.0f, 1.0f);
            effect->SetVector(handles.vec4SkyRefProj, &skyRefProj);
            effect->SetFloat(handles.fSkyRefWeight, weight);
            R.nCloudSkyRefFrame = drawPass(handles.techCloudsSkyRef, R.CloudSkyRefSurf, 1.0f, 1.0f, skyRefRecent, kProfCloudsSkyRef)
                ? FrameHistory::Frame() : 0;
        }
        // SSR resolves before the next fog pass. Store the upper hemisphere
        // in scene exposure for directions outside the camera frustum.
        if (rayClouds && EnsureRayCloudMap(pDevice) && R.nRayCloudFrame != FrameHistory::Frame())
        {
            static GtaIV::RayCloudHistory history;
            const unsigned now = FrameHistory::Frame();
            const bool tile = R.nRayCloudFrame && FrameHistory::CanReproject(R.nRayCloudFrame) &&
                !history.Discontinuous(layer.w,shape.x,lightStrength);
            // Clouds drift slowly; once the hemisphere is seeded, refresh tiles
            // on alternating frames while keeping the hemisphere frame valid.
            if (tile && R.rayCloudFullUpdates > 0 && (FrameHistory::Frame() & 1u))
            {
                R.nRayCloudFrame = FrameHistory::Frame();
            }
            else
            {
                const unsigned index = tile ? history.Pick(now,R.rayCloudSize/R.RayCloudTileSize(),
                    worldX.z,worldY.z,worldZ.z,sun.x,sun.y,sun.z,R.Cloud.wind,
                    R.waterGuideFrame && now-R.waterGuideFrame <= 2u,
                    R.vehicleGlassRequestFrame && now-R.vehicleGlassRequestFrame <= 2u) : 0u;
                update = GtaIV::RayCloudUpdate::Plan(R.rayCloudSize, R.RayCloudTileSize(),
                    index, tile, clouds.width, clouds.height);
                const float extent = float(update.extent);
                auto drawHemisphere = [&]
                {
                    if (!update.width || !update.height) return false;
                    ProfilerScope timedRay(pDevice, kProfCloudsDXR);
                    if (!R.fineReflections)
                        return drawPass(handles.techRayClouds, R.RayCloudSurf, extent, extent, false, -1);

                    // Scene history lives in previousClouds. The scene march below
                    // overwrites both scratch targets before reading them again.
                    rayU = update.MapAxis(update.x, update.width, R.rayCloudSize);
                    rayV = update.MapAxis(update.y, update.height, R.rayCloudSize);
                    const D3DXVECTOR4 rect(rayU.origin, rayV.origin, rayU.span, rayV.span);
                    const D3DXVECTOR4 scratch(update.width / halfWidth, update.height / halfHeight,
                        0.5f / halfWidth, 0.5f / halfHeight);
                    if (FAILED(effect->SetVector(handles.vec4RayRect, &rect)) ||
                        FAILED(effect->SetVector(handles.vec4RaySums, &scratch)))
                        return false;
                    const bool marched = drawPass(handles.techRayCloudMarch, sums.surface, float(update.width), float(update.height),
                        false, -1);
                    if (FAILED(real->SetRenderTarget(1, nullptr)) || !marched) return false;
                    auto filter = [&](D3DTEXTUREFILTERTYPE mode) {
                        return !update.Upscale() || (SetDataSamplerStates(pDevice, 8, mode) &&
                            SetDataSamplerStates(pDevice, 9, mode));
                    };
                    const bool drawn = filter(D3DTEXF_LINEAR) &&
                        drawPass(handles.techRayCloudLight, R.RayCloudSurf, extent, extent, false, -1);
                    const bool unbound = SetTextureBoth(pDevice, 8, nullptr) && SetTextureBoth(pDevice, 9, nullptr);
                    return filter(D3DTEXF_POINT) && unbound && drawn;
                };
                R.nRayCloudFrame = drawHemisphere() ? FrameHistory::Frame() : 0;
                if (R.nRayCloudFrame)
                {
                    history.Commit(now,tile,index,layer.w,shape.x,lightStrength);
                    R.rayCloudEye[0] = worldX.w;
                    R.rayCloudEye[1] = worldY.w;
                    R.rayCloudEye[2] = worldZ.w;
                    if (tile) ++R.rayCloudTileUpdates;
                    else ++R.rayCloudFullUpdates;
                }
            }
        }
        // The march into its two targets, then its light into the half size clouds.
        const bool marched = drawPass(handles.techCloudsMarch, sums.surface, halfWidth, halfHeight, false, kProfCloudsMarch);
        const bool detached = SUCCEEDED(real->SetRenderTarget(1, nullptr));
        // Without history the resolve would just copy the light pass.
        if (marched && detached &&
            drawPass(handles.techCloudsLight, lit.surface, halfWidth, halfHeight, false, kProfCloudsLight) &&
            (!history || (SetTextureBoth(pDevice, 8, nullptr) &&
                drawPass(handles.techCloudsResolve, sums.surface, halfWidth, halfHeight, false, kProfCloudsResolve))) &&
            drawPass(handles.techCloudsComposite, sceneSurface, width, height, true, kProfCloudsComposite))
        {
            status("drawn");
            std::swap(previousClouds, output);
            R.cloudHistoryEye[0] = worldX.w;
            R.cloudHistoryEye[1] = worldY.w;
            R.cloudHistoryEye[2] = worldZ.w;
            R.cloudHistoryWind[0] = wind.x;
            R.cloudHistoryWind[1] = wind.y;
            R.nCloudAccumFrame = FrameHistory::Frame();
        }
        else
            R.nCloudAccumFrame = 0;
    }
    else if (auto* halfTarget = reflection && halfReflection ? ReflectionHalfTarget(pDevice, width, height) : nullptr)
    {
        // Depth-test the upscaled result against the reflection at its original size.
        const bool drawn = SUCCEEDED(real->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE)) &&
            drawPass(directClouds, halfTarget->surf, float(halfTarget->width), float(halfTarget->height), false, kProfCloudsMarch);
        if (drawn && SUCCEEDED(real->SetRenderState(D3DRS_ZENABLE, D3DZB_TRUE)))
        {
            reflectionHalf = halfTarget->tex;
            if (drawPass(handles.techCloudsUpscale, sceneSurface, width, height, true, kProfCloudsComposite))
            {
                status("drawn at half resolution");
                if (paraboloid)
                {
                    ++R.carCloudMarches;
                    R.carCloudFrame = FrameHistory::Frame();
                    R.carCloudSize = halfTarget->width;
                }
            }
        }
    }
    else if (drawPass(directClouds, sceneSurface, width, height, true, kProfCloudsMarch))
    {
        status("drawn at full resolution");
        if (paraboloid)
        {
            ++R.carCloudMarches;
            R.carCloudFrame = FrameHistory::Frame();
            R.carCloudSize = UINT(width);
        }
    }

    SAFE_RELEASE(sceneSurface);
}
