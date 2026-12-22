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

export module headlightglints;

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

using namespace PostFxProfiler;
using namespace PostFxPass;

// Headlight glints (HeadlightGlints.fx): at the start of the game's light shaft loop, once every light
// of the main view is drawn, added to the lit scene they were drawn into. Whatever the pass changes is
// put back for the shafts.
export void RenderHeadlightGlints(IDirect3DDevice9* pDevice)
{
    auto& R = PostFxResources;
    R.nGlintsLastLights = 0;
    auto skip = [&](const char* why) { R.szGlintsStatus = why; };
    if (!R.GGXLightingEnabled() || R.fLightsGGX <= 0.0f)
        return skip("GGX Lighting off");
    if (R.fLightsGGXGlints <= 0.0f)
        return skip("off in the ini");
    if (!R.HeadlightGlintsEffect)
        return skip("no effect");
    if (!R.nGlintCandidates)
        return skip("no headlights");
    if (!pDevice || !R.mNormalRT || !R.mSpecularRT || !R.mNormalRT->mD3DTexture || !R.mSpecularRT->mD3DTexture)
        return skip("no G-buffer");
    IDirect3DTexture9* depth = LightingDepth();
    if (!depth)
        return skip("no depth");
    rage::grcViewport* vp = rage::GetCurrentViewport();
    if (!vp)
        return skip("no viewport");
    D3DSURFACE_DESC desc = {};
    if (FAILED(R.mNormalRT->mD3DTexture->GetLevelDesc(0, &desc)))
        return skip("no G-buffer");

    ProfilerScope timed(pDevice, kProfGlints);
    // The nearest headlights.
    const D3DXMATRIX& viewInv = *(const D3DXMATRIX*)vp->mViewInverseMatrix;
    auto* candidates = R.GlintCandidates;
    const uint32_t found = R.nGlintCandidates;
    constexpr uint32_t kLights = PostFxResource::kGlintLights;
    const uint32_t count = (std::min)(found, kLights);
    // Glints add independently. Rank the candidates only when some must be dropped.
    if (found > kLights)
    {
        for (uint32_t i = 0; i < found; ++i)
        {
            const float dx = candidates[i].position[0] - viewInv.m[3][0];
            const float dy = candidates[i].position[1] - viewInv.m[3][1];
            const float dz = candidates[i].position[2] - viewInv.m[3][2];
            candidates[i].distance = dx * dx + dy * dy + dz * dz;
        }
        std::partial_sort(candidates, candidates + count, candidates + found,
                          [](const auto& a, const auto& b) { return a.distance < b.distance; });
    }

    D3DXVECTOR4 position[kLights] = {}, direction[kLights] = {}, right[kLights] = {}, colour[kLights] = {};
    for (uint32_t i = 0; i < count; ++i)
    {
        const auto& g = candidates[i];
        float d[3] = { g.direction[0], g.direction[1], g.direction[2] };
        const float len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        if (len > 1e-3f)
            for (auto& c : d)
                c /= len;
        // The car's level right, dir x up, as SetLightGGXShape takes it; a light aimed straight up
        // or down, or a lamp alone, keeps one lamp.
        const float kx = d[1], ky = -d[0];
        const float rlen = std::sqrt(kx * kx + ky * ky);
        const bool level = rlen > 1e-3f;
        // The game's own highlight ends at about two thirds of the light's radius.
        position[i] = D3DXVECTOR4(g.position[0], g.position[1], g.position[2], level && g.twin ? R.fLightsGGXHeadlights : 0.0f);
        direction[i] = D3DXVECTOR4(d[0], d[1], d[2], 1.0f / (0.66f * g.radius));
        right[i] = D3DXVECTOR4(level ? kx / rlen : 0.0f, level ? ky / rlen : 0.0f, 0.0f, 0.0f);
        colour[i] = D3DXVECTOR4(g.colour[0], g.colour[1], g.colour[2], 0.0f);
    }

    ID3DXEffect* effect = R.HeadlightGlintsEffect;
    const auto& h = R.GlintHandles;
    const float width = float(desc.Width), height = float(desc.Height);
    const D3DMATRIX& proj = *(const D3DMATRIX*)vp->mProjectionMatrix;
    const D3DXVECTOR4 projInfo = ProjInfo(proj, width, height);
    D3DXVECTOR4 toView[3];
    WorldToViewRows(vp, toView);
    const D3DXVECTOR4 worldX(toView[0].x, toView[1].x, toView[2].x, viewInv.m[3][0]);
    const D3DXVECTOR4 worldY(toView[0].y, toView[1].y, toView[2].y, viewInv.m[3][1]);
    const D3DXVECTOR4 worldZ(toView[0].z, toView[1].z, toView[2].z, viewInv.m[3][2]);
    const float invSize[2] = { 1.0f / width, 1.0f / height };
    const D3DXVECTOR4 glint(R.fLightsGGXGlints, R.fLightsGGXGlintsGloss, R.fLightsGGXGlintsSize, R.fLightsGGXGlintsMax);
    // Glints_PS stops at fLightCount. Leave the unused array tails untouched.
    if (FAILED(effect->SetVector(h.vec4ProjInfo, &projInfo)) ||
        FAILED(effect->SetFloat(h.fNearPlane, vp->mNearClip)) ||
        FAILED(effect->SetFloat(h.fLogDepthRange, FrameHistory::LogDepthRange(vp->mNearClip, vp->mFarClip))) ||
        FAILED(effect->SetVector(h.vec4WorldX, &worldX)) ||
        FAILED(effect->SetVector(h.vec4WorldY, &worldY)) ||
        FAILED(effect->SetVector(h.vec4WorldZ, &worldZ)) ||
        FAILED(effect->SetFloatArray(h.vec2InvSize, invSize, 2)) ||
        FAILED(effect->SetVector(h.vec4Glint, &glint)) ||
        FAILED(effect->SetFloat(h.fLightCount, float(count))) ||
        FAILED(effect->SetVectorArray(h.vec4LightPos, position, count)) ||
        FAILED(effect->SetVectorArray(h.vec4LightDir, direction, count)) ||
        FAILED(effect->SetVectorArray(h.vec4LightRight, right, count)) ||
        FAILED(effect->SetVectorArray(h.vec4LightColour, colour, count)))
        return skip("glint parameters failed");

    ScreenSpacePass state(pDevice, kAdditiveRGBStates, 0x07u);
    D3DVIEWPORT9 viewport = { 0, 0, desc.Width, desc.Height, 0.0f, 1.0f };
    if (!state || FAILED(pDevice->SetViewport(&viewport)) || FAILED(pDevice->SetVertexShader(nullptr)))
        return skip("quad setup failed");

    const FixedSampler inputs[] = { { depth }, { R.mNormalRT->mD3DTexture }, { R.mSpecularRT->mD3DTexture } };
    if (!DrawFixedSamplerPass(pDevice, effect, h.techGlints, inputs, ScreenQuad::Full(width, height)))
        return skip("draw failed");
    R.szGlintsStatus = "drawn";
    R.nGlintsLastLights = count;
}
