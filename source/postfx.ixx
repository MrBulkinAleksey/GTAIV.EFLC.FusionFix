module;

#include <common.hxx>
#include <raytracing_scene_protocol.hpp>
#include "nightshadows/ShadowLookupLayout.hpp"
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

export module postfx;

import common;
import comvars;
import d3dx9_43;
import drawcapture;
import framegeneration;
import framehistory;
import hdr;
import natives;
import occlusion;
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
import firstperson;
import vehicleboxshadows;
import ssr;
import ambientocclusion;
import contactshadows;
import indirectlight;
import skinscattering;
import volumetricclouds;
import pbrsky;
import wetground;
import headlightglints;
import gpugrass;
import waterfarlayer;
import waterreflections;
import sharpening;
import inireload;
import skytrace;
import timecycext;

#ifndef SAFE_RELEASE
#define SAFE_RELEASE(p) { if (p) { (p)->Release(); (p)=NULL; } }
#endif

// Binding through both the game's device wrapper and the real device: see RageDirect3DDevice9::SetTextureBoth. SSGI's
// accumulation read the G-buffer normals as its depth while the right depth was "bound" through the wrapper alone.
using RageDirect3DDevice9::RealDevice;
using RageDirect3DDevice9::SetTextureBoth;
using RageDirect3DDevice9::SetSamplerStateBoth;
using namespace PostFxProfiler;
using namespace PostFxPass;

class PostFX
{
private:
    struct VertexFormat
    {
        float Pos[3];
        float TexCoord[2];
    };

    static inline IDirect3DVertexBuffer9* mQuadVertexBuffer;
    static inline IDirect3DVertexDeclaration9* mQuadVertexDecl;

    static inline UINT lastoffset = 0;
    static inline UINT laststride = 0;

    static inline IDirect3DVertexBuffer9* last_VertexBuffer = 0;
    static inline IDirect3DVertexDeclaration9* last_VertexDecl = 0;

    static inline IDirect3DBaseTexture9* prePostFx[PostfxTextureCount] = { 0 };
    static inline DWORD Samplers[PostfxTextureCount] = { D3DTEXF_LINEAR };
    static inline HMODULE hm = NULL;

    static void saveRenderState()
    {
        IDirect3DDevice9* pDevice = rage::grcDevice::GetD3DDevice();
        for (int i = 0; i < PostfxTextureCount; i++)
        {
            pDevice->GetTexture(i, &prePostFx[i]);
            pDevice->GetSamplerState(i, D3DSAMP_MAGFILTER, &Samplers[i]);
        }
    }

    static void restoreRenderState()
    {
        IDirect3DDevice9* pDevice = rage::grcDevice::GetD3DDevice();
        for (int i = 0; i < PostfxTextureCount; i++)
        {
            SetTextureBoth(pDevice, i, prePostFx[i]);
            pDevice->SetSamplerState(i, D3DSAMP_MAGFILTER, Samplers[i]);
            SAFE_RELEASE(prePostFx[i]);
        }
    }

    // SSR, contact shadow and debug targets are D3DPOOL_DEFAULT, and the SSR effect keeps a
    // reference to every texture set on it. Reset fails while any of that is still held, so
    // this runs on device loss, before Reset, and again ahead of recreating them.
    static void ReleaseScreenSpaceTargets()
    {
        if (PostFxResources.bRTGlassBound)
            UnbindGlassReflections();
        if (auto effect = PostFxResources.SSREffect)
        {
            D3DXEFFECT_DESC effectDesc = {};
            if (SUCCEEDED(effect->GetDesc(&effectDesc)))
            {
                for (UINT i = 0; i < effectDesc.Parameters; ++i)
                {
                    D3DXHANDLE param = effect->GetParameter(nullptr, i);
                    D3DXPARAMETER_DESC paramDesc = {};
                    if (param && SUCCEEDED(effect->GetParameterDesc(param, &paramDesc)) &&
                        paramDesc.Type >= D3DXPT_TEXTURE && paramDesc.Type <= D3DXPT_TEXTURECUBE)
                        effect->SetTexture(param, nullptr);
                }
            }
        }
        if (auto pDevice = rage::grcDevice::GetD3DDevice())
        {
            SetTextureBoth(pDevice, 3, nullptr);
            SetTextureBoth(pDevice, 8, nullptr);
            SetTextureBoth(pDevice, 9, nullptr);
            SetTextureBoth(pDevice, 11, nullptr);
        }
        PostFxResources.bGIBound = false;
        PostFxResources.bMaterialIdBound = false;
        SAFE_RELEASE(PostFxResources.SSRSurf);
        if (PostFxResources.SSRTex)
        {
            PostFxResources.SSRTex->Destroy();
            PostFxResources.SSRTex = nullptr;
        }
        SAFE_RELEASE(PostFxResources.vehicleGlassSurf);
        SAFE_RELEASE(PostFxResources.vehicleGlassTex);
        PostFxResources.vehicleGlassFrame = 0;
        SAFE_RELEASE(PostFxResources.SSRHistorySurf);
        if (PostFxResources.SSRHistoryTex)
        {
            PostFxResources.SSRHistoryTex->Destroy();
            PostFxResources.SSRHistoryTex = nullptr;
        }
        PostFxResources.environmentFrame = 0;
        SAFE_RELEASE(PostFxResources.RTEnvironmentSurf);
        if (PostFxResources.RTEnvironmentTex)
        {
            PostFxResources.RTEnvironmentTex->Destroy();
            PostFxResources.RTEnvironmentTex = nullptr;
        }
        SAFE_RELEASE(PostFxResources.RTReflectionSurf);
        if (PostFxResources.RTReflectionTex)
        {
            PostFxResources.RTReflectionTex->Destroy();
            PostFxResources.RTReflectionTex = nullptr;
        }
        PostFxResources.bRTReflectionValid = false;
        PostFxResources.nRTReflectionFrame = 0;
        if (PostFxResources.RTGlassReflectionTex)
        {
            PostFxResources.RTGlassReflectionTex->Destroy();
            PostFxResources.RTGlassReflectionTex = nullptr;
        }
        PostFxResources.nRTGlassReflectionFrame = 0;
        SAFE_RELEASE(PostFxResources.SSRDenoisedSurf);
        if (PostFxResources.SSRDenoisedTex)
        {
            PostFxResources.SSRDenoisedTex->Destroy();
            PostFxResources.SSRDenoisedTex = nullptr;
        }
        PostFxResources.bSSRDenoised = false;
        SAFE_RELEASE(PostFxResources.SSRHalfSurf);
        SAFE_RELEASE(PostFxResources.SSRHalfDenoisedSurf);
        SAFE_RELEASE(PostFxResources.SSRMarchDepthSurf);
        for (int i = 0; i < 2; ++i)
        {
            SAFE_RELEASE(PostFxResources.SSRTraceSurf[i]);
            SAFE_RELEASE(PostFxResources.SSRFallbackSurf[i]);
            SAFE_RELEASE(PostFxResources.SSRSpreadSurf[i]);
            SAFE_RELEASE(PostFxResources.SSRHitDistSurf[i]);
        }
        for (auto* rt : { &PostFxResources.SSRHalfTex, &PostFxResources.SSRHalfDenoisedTex, &PostFxResources.SSRTraceTex[0],
                          &PostFxResources.SSRTraceTex[1], &PostFxResources.SSRFallbackTex[0], &PostFxResources.SSRFallbackTex[1],
                          &PostFxResources.SSRSpreadTex[0], &PostFxResources.SSRSpreadTex[1], &PostFxResources.SSRHitDistTex[0],
                          &PostFxResources.SSRHitDistTex[1], &PostFxResources.SSRMarchDepthTex })
        {
            if (*rt)
            {
                (*rt)->Destroy();
                *rt = nullptr;
            }
        }
        PostFxResources.SSRResult = nullptr;
        for (int i = 0; i < 2; ++i)
        {
            SAFE_RELEASE(PostFxResources.AOAccumSurf[i]);
            if (PostFxResources.AOAccumTex[i])
            {
                PostFxResources.AOAccumTex[i]->Destroy();
                PostFxResources.AOAccumTex[i] = nullptr;
            }
        }
        PostFxResources.nAOAccumFrame = 0;
        for (auto* rt : { &PostFxResources.ContactRawTex, &PostFxResources.ContactRawHalfTex, &PostFxResources.ContactTex,
                          &PostFxResources.ContactAccumTex[0], &PostFxResources.ContactAccumTex[1] })
        {
            if (*rt)
            {
                (*rt)->Destroy();
                *rt = nullptr;
            }
        }
        SAFE_RELEASE(PostFxResources.ContactRawSurf);
        SAFE_RELEASE(PostFxResources.ContactRawHalfSurf);
        SAFE_RELEASE(PostFxResources.ContactSurf);
        SAFE_RELEASE(PostFxResources.ContactAccumSurf[0]);
        SAFE_RELEASE(PostFxResources.ContactAccumSurf[1]);
        PostFxResources.ContactResult = nullptr;
        PostFxResources.nContactAccumFrame = 0;
        PostFxResources.bContactValid = false;
        PostFxResources.bGlassFrameValid = false;
        SAFE_RELEASE(PostFxResources.SSRDebugSurf);
        if (PostFxResources.SSRDebugTex)
        {
            PostFxResources.SSRDebugTex->Destroy();
            PostFxResources.SSRDebugTex = nullptr;
        }
        for (int half = 0; half < 2; ++half)
            for (int i = 0; i < 2; ++i)
            {
                SAFE_RELEASE(PostFxResources.SSRAccumSurf[half][i]);
                if (PostFxResources.SSRAccumTex[half][i])
                {
                    PostFxResources.SSRAccumTex[half][i]->Destroy();
                    PostFxResources.SSRAccumTex[half][i] = nullptr;
                }
            }
        PostFxResources.nSSRAccumFrame = 0;
        for (auto* rt : { &PostFxResources.GIRawTex, &PostFxResources.GIDenoisedTex, &PostFxResources.GIAccumTex[0], &PostFxResources.GIAccumTex[1], &PostFxResources.GIFullTex })
        {
            if (*rt)
            {
                (*rt)->Destroy();
                *rt = nullptr;
            }
        }
        SAFE_RELEASE(PostFxResources.GIRawSurf);
        SAFE_RELEASE(PostFxResources.GIDenoisedSurf);
        SAFE_RELEASE(PostFxResources.GIAccumSurf[0]);
        SAFE_RELEASE(PostFxResources.GIAccumSurf[1]);
        SAFE_RELEASE(PostFxResources.GIFullSurf);
        PostFxResources.GIResult = nullptr;
        SAFE_RELEASE(PostFxResources.SceneDepthSurf);
        if (PostFxResources.SceneDepthTex)
        {
            PostFxResources.SceneDepthTex->Destroy();
            PostFxResources.SceneDepthTex = nullptr;
        }
        PostFxResources.nSceneDepthFrame = 0;
        for (int i = 0; i < 3; ++i)
        {
            SAFE_RELEASE(PostFxResources.CloudSurf[i]);
            if (PostFxResources.CloudTex[i])
            {
                PostFxResources.CloudTex[i]->Destroy();
                PostFxResources.CloudTex[i] = nullptr;
            }
        }
        PostFxResources.nCloudAccumFrame = 0;
        for (auto& target : PostFxResources.CloudReflectionHalf)
        {
            SAFE_RELEASE(target.surf);
            SAFE_RELEASE(target.tex);
            target = {};
        }
        PostFxResources.CloudReflectionHalfSurf = nullptr;
        PostFxResources.CloudReflectionHalfTex = nullptr;
        SAFE_RELEASE(PostFxResources.RayCloudSurf);
        SAFE_RELEASE(PostFxResources.RayCloudTex);
        PostFxResources.nRayCloudFrame = 0;
        SAFE_RELEASE(PostFxResources.CloudSkyRefSurf);
        if (PostFxResources.CloudSkyRefTex)
        {
            PostFxResources.CloudSkyRefTex->Destroy();
            PostFxResources.CloudSkyRefTex = nullptr;
        }
        {
            auto& R = PostFxResources;
            std::pair<rage::grcRenderTargetPC**, IDirect3DSurface9**> skyTables[] =
                { { &R.SkyTransmittanceTex, &R.SkyTransmittanceSurf }, { &R.SkyMultiScatterTex, &R.SkyMultiScatterSurf }, { &R.SkyViewTex, &R.SkyViewSurf } };
            for (auto [tex, surf] : skyTables)
            {
                SAFE_RELEASE(*surf);
                if (*tex)
                {
                    (*tex)->Destroy();
                    *tex = nullptr;
                }
            }
            R.fSkyTablesHaze = -1.0f;
            R.nSkyViewFrame = 0;
        }
        for (int i = 0; i < 2; ++i)
        {
            SAFE_RELEASE(PostFxResources.CloudMarchSurf[i]);
            if (PostFxResources.CloudMarchTex[i])
            {
                PostFxResources.CloudMarchTex[i]->Destroy();
                PostFxResources.CloudMarchTex[i] = nullptr;
            }
        }
        for (int i = 0; i < 2; ++i)
        {
            SAFE_RELEASE(PostFxResources.SkinLightSurf[i]);
            if (PostFxResources.SkinLightTex[i])
            {
                PostFxResources.SkinLightTex[i]->Destroy();
                PostFxResources.SkinLightTex[i] = nullptr;
            }
        }
        PostFxResources.nGIAccumFrame = 0;
        PostFxResources.bSSRDebugValid = false;
        PostFxResources.bSSRTraceHalfValid = false;
        PostFxResources.bSSRValidThisFrame = false;
        PostFxResources.nSSRHistoryFrame = 0;
        PostFxResources.bSSRHistorySuspended = false;
        PostFxResources.bSSRReprojValid = false;
    }

    // From OnDeviceLost until OnDeviceReset has made the targets again. The game resets the device on the main thread
    // while the render thread still draws: a frame drawn in between found AO's targets released and crashed. Each hook
    // that starts our passes leaves them out meanwhile; it narrows the window, the passes still check their targets.
    static inline std::atomic<bool> bDeviceLost = false;

    static void __fastcall OnDeviceLost()
    {
        bDeviceLost = true;
        FusionLog::Write("PostFx", "Device", "lost, thread %lu", GetCurrentThreadId());
        PostFxResources.ReleaseTextures();
        PostFxResources.ReleaseWaterMask();
        UnbindGlassReflections();
        SAFE_RELEASE(PostFxResources.GlassParamsTex);
        VehicleBoxShadows::ReleaseShapes();
        ReleaseScreenSpaceTargets();
        TemporalAA::ReleaseResources();
        // PostFxResources.mSpecularAoRT    =nullptr;
        PostFxResources.mNormalRT = nullptr;
        PostFxResources.mDiffuseRT = nullptr;
        PostFxResources.mMaterialIdRT = nullptr;
        // PostFxResources.mSpecularRT      =nullptr;
        // PostFxResources.mDepthRT         =nullptr;
        // PostFxResources.mStencilRT       =nullptr;
        PostFxResources.mFullScreenRT = nullptr;
        // PostFxResources.mFullScreenRT2   =nullptr;
        PostFxResources.mHalfScreenRT = nullptr;
        // PostFxResources.mCascadeAtlasRT  =nullptr;
        // PostFxResources.mQuarterScreenRT =nullptr;
        // PostFxResources.mBloomRT         =nullptr;
        // PostFxResources.mCurrentLum      =nullptr;

        if (mQuadVertexBuffer)
        {
            mQuadVertexBuffer->Release();
            mQuadVertexBuffer = nullptr;
        }

        if (mQuadVertexDecl)
        {
            mQuadVertexDecl->Release();
            mQuadVertexDecl = nullptr;
        }
        if (PostFxResources.AOEffect)
            PostFxResources.AOEffect->OnLostDevice();
        if (PostFxResources.SSREffect)
            PostFxResources.SSREffect->OnLostDevice();
        if (PostFxResources.CloudsEffect)
            PostFxResources.CloudsEffect->OnLostDevice();
        if (PostFxResources.SkyEffect)
            PostFxResources.SkyEffect->OnLostDevice();
        EffectBindings().clear();
        if (PostFxResources.WetGroundEffect)
            PostFxResources.WetGroundEffect->OnLostDevice();
        if (PostFxResources.HeadlightGlintsEffect)
            PostFxResources.HeadlightGlintsEffect->OnLostDevice();
        GpuGrass::OnDeviceLost();
        WaterFarLayer::OnDeviceLost();
        if (PostFxResources.HiZEffect)
            PostFxResources.HiZEffect->OnLostDevice();
        PostFxResources.ReleaseHiZ();
        PostFxResources.ReleaseWetCopies();
        ReleaseProfiler();

        for (auto i = 0; i < PostFxResources.nAmbientOcclusionMaxMipLevel; ++i)
            SAFE_RELEASE(PostFxResources.AOCamDepthSurf[i]);
        SAFE_RELEASE(PostFxResources.AOSurf);
        SAFE_RELEASE(PostFxResources.AOBlurSurf);

        if (PostFxResources.AOCamDepthTex)
        {
            PostFxResources.AOCamDepthTex->Destroy();
            PostFxResources.AOCamDepthTex = nullptr;
        }
        if (PostFxResources.AOTex)
        {
            PostFxResources.AOTex->Destroy();
            PostFxResources.AOTex = nullptr;
        }
        if (PostFxResources.AOBlurTex)
        {
            PostFxResources.AOBlurTex->Destroy();
            PostFxResources.AOBlurTex = nullptr;
        }
    }

    // The G-buffer targets, looked up by name once a frame (lighting phase, fog pass) and not only at a
    // device reset: the game creates them anew when the render scale changes, as turning FSR on or off
    // does, and the ones kept from before were another texture by then. SSR and SSGI read a depth that
    // was not this frame's, and the accumulations, testing it against last frame's copy, dropped their
    // history on every pixel.
    static void RefreshGBufferTargets()
    {
        PostFxResources.mNormalRT = rage::grcTextureFactoryPC::GetRTByName("_DEFERRED_GBUFFER_1_");
        PostFxResources.mDiffuseRT = rage::grcTextureFactoryPC::GetRTByName("_DEFERRED_GBUFFER_0_");
        PostFxResources.mSpecularRT = rage::grcTextureFactoryPC::GetRTByName("_DEFERRED_GBUFFER_2_");
        PostFxResources.mDepthRT = rage::grcTextureFactoryPC::GetRTByName("_DEFERRED_GBUFFER_3_");
        // Not the stencil buffer: the G-buffer pass writes each material's ID (whole steps of 1/255)
        // to it, as R32F or R16F, for the lighting and fog shaders.
        PostFxResources.mMaterialIdRT = rage::grcTextureFactoryPC::GetRTByName("_STENCIL_BUFFER_");
    }

    static void __fastcall OnDeviceReset()
    {
        RefreshGBufferTargets();
        // PostFxResources.mCascadeAtlasRT = rage::grcTextureFactoryPC::GetRTByName( "CASCADE_ATLAS"         );
        PostFxResources.mFullScreenRT = rage::grcTextureFactoryPC::GetRTByName("FullScreenCopy");
        // PostFxResources.mFullScreenRT2  = rage::grcTextureFactoryPC::GetRTByName( "FullScreenCopy2"       );
        PostFxResources.mHalfScreenRT = rage::grcTextureFactoryPC::GetRTByName("Quarter Screen 0");
        // PostFxResources.mQuarterScreenRT= rage::grcTextureFactoryPC::GetRTByName( "Blur Screen 0"         );
        // PostFxResources.mBloomRT        = rage::grcTextureFactoryPC::GetRTByName( "Blur Screen 2 Copy"    );
        // PostFxResources.mCurrentLum     = rage::grcTextureFactoryPC::GetRTByName( "Current Lum"           );

        auto width = *rage::grcDevice::ms_nActiveWidth;
        auto height = *rage::grcDevice::ms_nActiveHeight;

        PostFxResources.createTextures(width, height, hm);
        // Motion vectors, depth and the reactive mask at the size the scene renders at
        TemporalAA::CreateResources(RenderScale::ToRenderWidth(width), RenderScale::ToRenderHeight(height));

        D3DVERTEXELEMENT9 vertexDeclElements[] =
        {
            {0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
            {0, 12, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0},
            D3DDECL_END()
        };

        rage::grcDevice::GetD3DDevice()->CreateVertexDeclaration(vertexDeclElements, &mQuadVertexDecl);

        RealDevice(rage::grcDevice::GetD3DDevice())->CreateVertexBuffer(6 * sizeof(VertexFormat), 0, 0, D3DPOOL_DEFAULT, &mQuadVertexBuffer, NULL);

        VertexFormat* vertexData = 0;
        D3DXVECTOR2 pixelSize = D3DXVECTOR2(1.0f / width, 1.0f / height);

        mQuadVertexBuffer->Lock(0, 0, (void**)&vertexData, 0);

        vertexData[0] = { -1.0f - pixelSize.x, -1.0f + pixelSize.y, 0.0f, 0.0f, 1.0f };
        vertexData[1] = { -1.0f - pixelSize.x,  1.0f + pixelSize.y, 0.0f, 0.0f, 0.0f };
        vertexData[2] = { 1.0f - pixelSize.x, -1.0f + pixelSize.y, 0.0f, 1.0f, 1.0f };
        vertexData[3] = { -1.0f - pixelSize.x,  1.0f + pixelSize.y, 0.0f, 0.0f, 0.0f };
        vertexData[4] = { 1.0f - pixelSize.x,  1.0f + pixelSize.y, 0.0f, 1.0f, 0.0f };
        vertexData[5] = { 1.0f - pixelSize.x, -1.0f + pixelSize.y, 0.0f, 1.0f, 1.0f };

        mQuadVertexBuffer->Unlock();

        // The screen space effects work on the scene, at the size it renders at
        width = static_cast<int32_t>(RenderScale::ToRenderWidth(static_cast<uint32_t>(width)));
        height = static_cast<int32_t>(RenderScale::ToRenderHeight(static_cast<uint32_t>(height)));

        if (PostFxResources.AOEffect)
            PostFxResources.AOEffect->OnResetDevice();
        if (PostFxResources.SSREffect)
            PostFxResources.SSREffect->OnResetDevice();
        if (PostFxResources.CloudsEffect)
            PostFxResources.CloudsEffect->OnResetDevice();
        if (PostFxResources.SkyEffect)
            PostFxResources.SkyEffect->OnResetDevice();
        if (PostFxResources.WetGroundEffect)
            PostFxResources.WetGroundEffect->OnResetDevice();
        if (PostFxResources.HeadlightGlintsEffect)
            PostFxResources.HeadlightGlintsEffect->OnResetDevice();
        WaterFarLayer::OnDeviceReset();
        if (PostFxResources.HiZEffect)
            PostFxResources.HiZEffect->OnResetDevice();

        CreateScreenSpaceTargets(width, height);
        bDeviceLost = false;
    }

    static void CreateScreenSpaceTargets(int32_t width, int32_t height)
    {
        for (auto i = 0; i < PostFxResources.nAmbientOcclusionMaxMipLevel; ++i)
            SAFE_RELEASE(PostFxResources.AOCamDepthSurf[i]);
        SAFE_RELEASE(PostFxResources.AOSurf);
        SAFE_RELEASE(PostFxResources.AOBlurSurf);

        if (PostFxResources.AOCamDepthTex)
        {
            PostFxResources.AOCamDepthTex->Destroy();
            PostFxResources.AOCamDepthTex = nullptr;
        }
        if (PostFxResources.AOTex)
        {
            PostFxResources.AOTex->Destroy();
            PostFxResources.AOTex = nullptr;
        }
        if (PostFxResources.AOBlurTex)
        {
            PostFxResources.AOBlurTex->Destroy();
            PostFxResources.AOBlurTex = nullptr;
        }
        ReleaseScreenSpaceTargets();

        auto pDevice = rage::grcDevice::GetD3DDevice();

        auto aoDesc = rage::OwnRenderTargetDesc(rage::GRCFMT_UNKNOWN);

        aoDesc.mFormat = rage::GRCFMT_R32F;
        aoDesc.mLevels = PostFxResources.nAmbientOcclusionMaxMipLevel;
        PostFxResources.AOCamDepthTex = rage::CreateEmptyRenderTarget("AOCamDepthTex", width, height, 32, aoDesc);

        aoDesc.mLevels = 1;
        PostFxResources.SceneDepthTex = rage::CreateEmptyRenderTarget("SceneDepthCopy", width, height, 32, aoDesc, PostFxResources.SceneDepthSurf);
        PostFxResources.nSceneDepthFrame = 0;

        aoDesc.mFormat = rage::GRCFMT_L8;
        aoDesc.mLevels = 1;
        // At half size, the size of AOCamDepthTex's first mip
        const auto aoWidth = PostFxResources.bAmbientOcclusionHalfRes ? std::max(1, int(width) >> 1) : int(width);
        const auto aoHeight = PostFxResources.bAmbientOcclusionHalfRes ? std::max(1, int(height) >> 1) : int(height);
        PostFxResources.AOTex = rage::CreateEmptyRenderTarget("AOTex", aoWidth, aoHeight, 8, aoDesc);
        PostFxResources.AOBlurTex = rage::CreateEmptyRenderTarget("AOBlurTex", aoWidth, aoHeight, 8, aoDesc);
        if (PostFxResources.fAmbientOcclusionTemporal > 0.0f)
        {
            // 16-bit: blending a small share of each frame into 8 bits gets stuck on its steps.
            aoDesc.mFormat = rage::GRCFMT_R16F;
            static const char* names[2] = { "AOAccumTex0", "AOAccumTex1" };
            for (int i = 0; i < 2; ++i)
                PostFxResources.AOAccumTex[i] = rage::CreateEmptyRenderTarget(names[i], aoWidth, aoHeight, 16, aoDesc, PostFxResources.AOAccumSurf[i]);
        }

        {
            aoDesc.mFormat = rage::GRCFMT_A16B16G16R16F;
            aoDesc.mLevels = 1;
            PostFxResources.SSRTex = rage::CreateEmptyRenderTarget("SSRTex", width, height, 64, aoDesc, PostFxResources.SSRSurf);

            PostFxResources.SSRHistoryTex = rage::CreateEmptyRenderTarget("SSRHistoryTex", width, height, 64, aoDesc, PostFxResources.SSRHistorySurf);

            PostFxResources.RTEnvironmentTex = rage::CreateEmptyRenderTarget("RTEnvironmentTex",
                Upscaler::EnvironmentSide, Upscaler::EnvironmentSide, 64, aoDesc, PostFxResources.RTEnvironmentSurf);
            PostFxResources.RTReflectionTex = rage::CreateEmptyRenderTarget("RTReflectionTex", width, height, 64, aoDesc, PostFxResources.RTReflectionSurf);
            if (PostFxResources.RTReflectionSurf && pDevice)
                pDevice->ColorFill(PostFxResources.RTReflectionSurf, nullptr, D3DCOLOR_ARGB(0, 0, 0, 0));
            PostFxResources.bRTReflectionValid = false;
            PostFxResources.nRTReflectionFrame = 0;
            PostFxResources.RTGlassReflectionTex = rage::CreateEmptyRenderTarget("RTGlassReflectionTex",
                (std::max)(width / 2, 1), (std::max)(height / 2, 1), 64, aoDesc);

            PostFxResources.SSRDenoisedTex = rage::CreateEmptyRenderTarget("SSRDenoisedTex", width, height, 64, aoDesc, PostFxResources.SSRDenoisedSurf);

            PostFxResources.SSRHalfTex = rage::CreateEmptyRenderTarget("SSRHalfTex", width / 2, height / 2, 64, aoDesc, PostFxResources.SSRHalfSurf);
            {
                // At half size, or at full size with CloudsHalfResolution off: the clouds' passes take their size from
                // these targets.
                const int cloudDiv = PostFxResources.bVolumetricCloudsHalfRes ? 2 : 1;
                static const char* cloudNames[3] = { "CloudTex", "CloudAccumTex0", "CloudAccumTex1" };
                for (int i = 0; i < 3; ++i)
                    PostFxResources.CloudTex[i] = rage::CreateEmptyRenderTarget(cloudNames[i], width / cloudDiv, height / cloudDiv, 64, aoDesc, PostFxResources.CloudSurf[i]);
                PostFxResources.nCloudAccumFrame = 0;
                PostFxResources.CloudSkyRefTex = rage::CreateEmptyRenderTarget("CloudSkyRefTex", 1, 1, 64, aoDesc, PostFxResources.CloudSkyRefSurf);
                static const char* marchNames[2] = { "CloudMarchTex0", "CloudMarchTex1" };
                for (int i = 0; i < 2; ++i)
                    PostFxResources.CloudMarchTex[i] = rage::CreateEmptyRenderTarget(marchNames[i], width / cloudDiv, height / cloudDiv, 64, aoDesc, PostFxResources.CloudMarchSurf[i]);
                // Cleared: it is only ever blended into, and a NaN left in it would stay for good.
                if (PostFxResources.CloudSkyRefSurf && pDevice)
                    pDevice->ColorFill(PostFxResources.CloudSkyRefSurf, nullptr, D3DCOLOR_ARGB(0, 0, 0, 0));
                PostFxResources.nCloudSkyRefFrame = 0;
            }
            {
                // The PBR sky's tables (pbrsky.ixx), of fixed sizes; drawn again before their first use.
                auto& R = PostFxResources;
                R.SkyTransmittanceTex = rage::CreateEmptyRenderTarget("SkyTransmittanceTex", 256, 64, 64, aoDesc, R.SkyTransmittanceSurf);
                R.SkyMultiScatterTex = rage::CreateEmptyRenderTarget("SkyMultiScatterTex", 32, 32, 64, aoDesc, R.SkyMultiScatterSurf);
                R.SkyViewTex = rage::CreateEmptyRenderTarget("SkyViewTex", 192, 108, 64, aoDesc, R.SkyViewSurf);
                R.fSkyTablesHaze = -1.0f;
                R.nSkyViewFrame = 0;
            }
            PostFxResources.SSRHalfDenoisedTex = rage::CreateEmptyRenderTarget("SSRHalfDenoisedTex", width / 2, height / 2, 64, aoDesc, PostFxResources.SSRHalfDenoisedSurf);
            {
                static const char* fallbackNames[2] = { "SSRFallbackTex", "SSRHalfFallbackTex" };
                static const char* traceNames[2] = { "SSRTraceTex", "SSRHalfTraceTex" };
                for (int half = 0; half < 2; ++half)
                {
                    const auto w = half ? width / 2 : width, hgt = half ? height / 2 : height;
                    PostFxResources.SSRFallbackTex[half] = rage::CreateEmptyRenderTarget(fallbackNames[half], w, hgt, 64, aoDesc,
                        PostFxResources.SSRFallbackSurf[half]);
                    PostFxResources.SSRSpreadTex[half] = rage::CreateEmptyRenderTarget(half ? "SSRHalfSpreadTex" : "SSRSpreadTex", w, hgt,
                        64, aoDesc, PostFxResources.SSRSpreadSurf[half]);
                    PostFxResources.SSRTraceTex[half] = rage::CreateEmptyRenderTarget(traceNames[half], w, hgt, 64, aoDesc,
                        PostFxResources.SSRTraceSurf[half]);
                    if (PostFxResources.fSSRTemporalBlend > 0.0f)
                        PostFxResources.SSRHitDistTex[half] = rage::CreateEmptyRenderTarget(half ? "SSRHalfHitDistTex" : "SSRHitDistTex",
                            w, hgt, 64, aoDesc, PostFxResources.SSRHitDistSurf[half]);
                }
                auto marchDesc = rage::OwnRenderTargetDesc(rage::GRCFMT_R32F);
                PostFxResources.SSRMarchDepthTex = rage::CreateEmptyRenderTarget("SSRMarchDepthTex", width / 2, height / 2, 32, marchDesc,
                    PostFxResources.SSRMarchDepthSurf);
            }

            PostFxResources.ContactRawTex = rage::CreateEmptyRenderTarget("ContactShadowRawTex", width, height, 64, aoDesc, PostFxResources.ContactRawSurf);
            if (PostFxResources.bContactShadowsHalfRes)
            {
                PostFxResources.ContactRawHalfTex = rage::CreateEmptyRenderTarget("ContactShadowRawHalfTex", width / 2, height / 2, 64, aoDesc, PostFxResources.ContactRawHalfSurf);
            }
            // Smoothed and accumulated at the size they are marched at, brought up to full size last
            const int contactWidth = PostFxResources.bContactShadowsHalfRes ? width / 2 : width;
            const int contactHeight = PostFxResources.bContactShadowsHalfRes ? height / 2 : height;
            PostFxResources.ContactTex = rage::CreateEmptyRenderTarget("ContactShadowTex", contactWidth, contactHeight, 64, aoDesc, PostFxResources.ContactSurf);
            if (PostFxResources.fContactTemporalBlend > 0.0f)
            {
                static const char* names[2] = { "ContactShadowAccumTex0", "ContactShadowAccumTex1" };
                for (int i = 0; i < 2; ++i)
                    PostFxResources.ContactAccumTex[i] = rage::CreateEmptyRenderTarget(names[i], contactWidth, contactHeight, 64, aoDesc, PostFxResources.ContactAccumSurf[i]);
            }

            if (PostFxResources.fSSRTemporalBlend > 0.0f)
            {
                static const char* names[2][2] = { { "SSRAccumTex0", "SSRAccumTex1" }, { "SSRHalfAccumTex0", "SSRHalfAccumTex1" } };
                for (int half = 0; half < 2; ++half)
                    for (int i = 0; i < 2; ++i)
                        PostFxResources.SSRAccumTex[half][i] = rage::CreateEmptyRenderTarget(names[half][i], half ? width / 2 : width,
                            half ? height / 2 : height, 64, aoDesc, PostFxResources.SSRAccumSurf[half][i]);
            }

            {
                auto create = [&](rage::grcRenderTargetPC*& rt, IDirect3DSurface9*& surf, const char* name)
                {
                    rt = rage::CreateEmptyRenderTarget(name, width / 2, height / 2, 64, aoDesc, surf);
                };
                create(PostFxResources.GIRawTex, PostFxResources.GIRawSurf, "GIRawTex");
                create(PostFxResources.GIDenoisedTex, PostFxResources.GIDenoisedSurf, "GIDenoisedTex");
                create(PostFxResources.GIAccumTex[0], PostFxResources.GIAccumSurf[0], "GIAccumTex0");
                create(PostFxResources.GIAccumTex[1], PostFxResources.GIAccumSurf[1], "GIAccumTex1");
                PostFxResources.GIFullTex = rage::CreateEmptyRenderTarget("GIFullTex", width, height, 64, aoDesc, PostFxResources.GIFullSurf);
            }

            for (int i = 0; i < 2; ++i)
            {
                PostFxResources.SkinLightTex[i] = rage::CreateEmptyRenderTarget(i ? "SkinLightTex1" : "SkinLightTex0", width, height, 64, aoDesc, PostFxResources.SkinLightSurf[i]);
            }

            PostFxResources.SSRDebugTex = rage::CreateEmptyRenderTarget("SSRDebugTex", width, height, 64, aoDesc, PostFxResources.SSRDebugSurf);

            IDirect3DSurface9* oldRT = nullptr;
            pDevice->GetRenderTarget(0, &oldRT);
            for (auto* surf : { PostFxResources.SSRSurf, PostFxResources.SSRHistorySurf })
            {
                if (!surf)
                    continue;
                pDevice->SetRenderTarget(0, surf);
                pDevice->Clear(0, nullptr, D3DCLEAR_TARGET, D3DCOLOR_ARGB(0, 0, 0, 0), 1.0f, 0);
            }
            if (oldRT)
            {
                pDevice->SetRenderTarget(0, oldRT);
                oldRT->Release();
            }
        }

        auto& R = PostFxResources;
        if (R.AOCamDepthTex && R.AOCamDepthTex->mD3DTexture)
            for (auto i = 0; i < R.nAmbientOcclusionMaxMipLevel; ++i)
                R.AOCamDepthTex->mD3DTexture->GetSurfaceLevel(i, &R.AOCamDepthSurf[i]);
        if (R.AOTex && R.AOTex->mD3DTexture)
            R.AOTex->mD3DTexture->GetSurfaceLevel(0, &R.AOSurf);
        if (R.AOBlurTex && R.AOBlurTex->mD3DTexture)
            R.AOBlurTex->mD3DTexture->GetSurfaceLevel(0, &R.AOBlurSurf);
        FusionLog::Write("PostFx", "Device", "reset %dx%d, scene %dx%d, thread %lu, AO targets %s", int(*rage::grcDevice::ms_nActiveWidth),
                         int(*rage::grcDevice::ms_nActiveHeight), int(width), int(height), GetCurrentThreadId(), R.AOCamDepthSurf[0] && R.AOSurf && R.AOBlurSurf ? "made" : "MISSING");
    }

    static void Init()
    {
        static bool initialized = false;
        if (initialized)
            return;

        // none, fxaa, smaa, blend, edge
        UsePostFxAA = FusionFixSettings.GetRef("PREF_ANTIALIASING");
        IniReload::Add(OnIniReload);

        auto onLostCB = rage::grcDevice::Functor0(NULL, OnDeviceLost, NULL, 0);
        auto onResetCB = rage::grcDevice::Functor0(NULL, OnDeviceReset, NULL, 0);
        rage::grcDevice::RegisterDeviceCallbacks(onLostCB, onResetCB);

        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&Init, &hm);

        PostFxResources.loadShaders(rage::grcDevice::GetD3DDevice(), hm);

        OnDeviceReset();

        TemporalAA::ProfileMotion = [](IDirect3DDevice9* device, bool begin) { ProfilerMark(device, kProfMotion, begin); };
        HDROutput::ProfileOutput = [](IDirect3DDevice9* device, bool begin) { ProfilerMark(device, kProfHDROutput, begin); };
        Upscaler::Profile = [](IDirect3DDevice9* device, Upscaler::ProfilePart part, bool begin)
        {
            static constexpr int kSections[] =
            {
                kProfResolveReactive, kProfResolveUpscale, kProfFrameGeneration, kProfFrameGenerationCopies,
                kProfFrameGenerationGenerate, kProfFrameGenerationShow, kProfFrameGenerationPresent,
            };
            const auto i = static_cast<size_t>(part);
            if (i < std::size(kSections))
                ProfilerMark(device, kSections[i], begin);
        };
        DrawCapture::AddObserver(&CaptureDirectionalLight);
        RenderSkip::pBeforeEnvironmentUnlock = &CaptureRayEnvironment;
        RenderSkip::pKeepCameraEnvironment = []() -> bool { return PostFxResources.CameraEnvironment(); };
        RenderSkip::pSkipIndependentPasses = []() -> bool { return PostFxResources.SkipReflectionCaptures(); };
        {
            CIniReader hudIni("");
            PostFxResources.bRayTracingHudOverlay = hudIni.ReadInteger("DEBUG", "RayTracingHudOverlay", 0) != 0;
            IniReload::Add([](CIniReader& r) {
                PostFxResources.bRayTracingHudOverlay = r.ReadInteger("DEBUG", "RayTracingHudOverlay", 0) != 0;
                if (!PostFxResources.bRayTracingHudOverlay) PostFxResources.bHudOverlayValid = false;
            });
            FusionFix::onBeforePresent() += []() { ExtractHudOverlay(); };
        }
        RenderSkip::pCameraTarget = [](IDirect3DDevice9* real, bool effects) -> IDirect3DSurface9*
        {
            auto& R = PostFxResources;
            auto& stamp = effects ? R.effectLayerFrame : R.decalFrame;
            auto& layer = effects ? R.effectLayerSurf : R.decalSurf;
            auto& texture = effects ? R.effectLayerTex : R.decalTex;
            const auto format = effects ? D3DFMT_A16B16G16R16F : D3DFMT_A8R8G8B8;
            const auto frame = FrameHistory::Frame();
            if (stamp == frame) return layer;
            IDirect3DSurface9* surface = nullptr;
            if (FAILED(real->GetRenderTarget(0,&surface)) || !surface) return nullptr;
            D3DSURFACE_DESC d{}, old{};
            HRESULT hr = surface->GetDesc(&d);
            surface->Release();
            if (FAILED(hr) || d.MultiSampleType != D3DMULTISAMPLE_NONE) return nullptr;
            if (effects && d.Format != format) return nullptr;
            if (!layer || FAILED(layer->GetDesc(&old)) || old.Width != d.Width || old.Height != d.Height)
            {
                SAFE_RELEASE(layer);
                SAFE_RELEASE(texture);
                if (FAILED(real->CreateTexture(d.Width,d.Height,1,D3DUSAGE_RENDERTARGET,
                    format,D3DPOOL_DEFAULT,&texture,nullptr))) return nullptr;
                if (FAILED(texture->GetSurfaceLevel(0,&layer)))
                {
                    SAFE_RELEASE(texture);
                    return nullptr;
                }
            }
            if (FAILED(real->ColorFill(layer,nullptr,0))) return nullptr;
            if (effects)
            {
                RenderSkip::effectReplays = 0;
                RenderSkip::effectReplayFailed = false;
            }
            else RenderSkip::decalReplays = 0;
            stamp = frame;
            return layer;
        };
        RenderSkip::pVehicleGlassHistory = [](IDirect3DDevice9* real) -> IDirect3DSurface9*
        {
            auto& R = PostFxResources;
            if (!R.bGlassBound || !R.SSRHistorySurf || !R.SSREffectHandles.vehicleGlassTex) return nullptr;
            const auto frame = FrameHistory::Frame();
            if (R.vehicleGlassFrame == frame) return R.vehicleGlassSurf;
            // Allocate only when a marked forward glass draw actually appears.
            if (!R.vehicleGlassSurf)
            {
                D3DSURFACE_DESC desc{};
                if (FAILED(R.SSRHistorySurf->GetDesc(&desc)) ||
                    FAILED(real->CreateTexture(desc.Width, desc.Height, 1, D3DUSAGE_RENDERTARGET,
                        D3DFMT_A16B16G16R16F, D3DPOOL_DEFAULT, &R.vehicleGlassTex, nullptr))) return nullptr;
                if (FAILED(R.vehicleGlassTex->GetSurfaceLevel(0, &R.vehicleGlassSurf)))
                {
                    SAFE_RELEASE(R.vehicleGlassTex);
                    return nullptr;
                }
            }
            if (FAILED(real->ColorFill(R.vehicleGlassSurf, nullptr, 0))) return nullptr;
            R.vehicleGlassFrame = frame;
            return R.vehicleGlassSurf;
        };
        RenderSkip::pReflectionHistory = [](bool lens) -> IDirect3DSurface9*
        {
            auto& R = PostFxResources;
            if (!R.bSSRHistoryThisFrame || R.nSSRHistoryFrame != FrameHistory::Frame()) return nullptr;
            if (!R.SSREnabled() && (lens || (!R.RTReflectionsEnabled() && !R.RTWaterFlags()))) return nullptr;
            return R.SSRHistorySurf;
        };
        Upscaler::RayTracingRequested = []()
            {
                auto& R = PostFxResources;
                return R.RTReflectionsEnabled() || R.RTWaterFlags() || R.RTLightingEnabled(R.RTFeatureFlags());
            };
        Upscaler::QueryRayTracingTargets = [](Upscaler::RayTracingTargets& out) -> bool
            {
                auto& R = PostFxResources;
                const bool reflections = R.RTReflectionsEnabled();
                out.FeatureFlags = R.RTFeatureFlags();
                out.BuildFogCloud = [](auto& frame) { PostFxResources.BuildFogCloud(frame); };
                out.WaterFlags = R.RTWaterFlags();
                out.WaterIntensity = R.fRTWaterIntensity;
                out.WaterWind = std::clamp(R.Cloud.wind, 0.0f, 2.0f);
                if (out.WaterFlags && R.waterGuideFrame && R.waterGuideFrame == FrameHistory::Frame() &&
                    FrameHistory::Current().Valid && !memcmp(R.waterGuideCamera,
                        &FrameHistory::Current().ViewProjectionNoJitter._11, sizeof(R.waterGuideCamera)))
                    out.Water = R.WaterGuide;
                out.ScreenGIRange = R.fGIMaxDistance;
                out.ScreenGIIntensity = R.fGIIntensity;
                const float density = R.bInteriorScene ? 0.0008f : 0.0015f + 0.0025f * std::clamp(R.fWetness, 0.0f, 1.0f);
                out.SceneFogDensity = density;
                out.FogDensity = (std::max)(0.0f, density - AerialExtinction());
                // Aerial perspective already attenuates the background, but
                // has no visibility term for local beams or sun shafts.
                out.FogLightDensity = density * R.fRTVolumeLightBoost;
                out.CloudCover = std::clamp(R.Cloud.coverage, 0.0f, 1.0f);
                out.ScreenGIRayLength = R.fGIRayLength;
                if ((!reflections && !out.WaterFlags && !R.RTLightingEnabled(out.FeatureFlags)) || !R.mNormalRT || !R.mNormalRT->mD3DTexture ||
                    !R.mSpecularRT || !R.mSpecularRT->mD3DTexture || !R.RTReflectionTex || !R.RTReflectionTex->mD3DTexture)
                    return false;
                out.Enabled = true;
                out.Normal = R.mNormalRT->mD3DTexture;
                out.Specular = R.mSpecularRT->mD3DTexture;
                out.MaterialId = reflections && R.mMaterialIdRT ? R.mMaterialIdRT->mD3DTexture : nullptr;
                out.Reflection = R.RTReflectionTex->mD3DTexture;
                const uint32_t age = FrameHistory::Frame() - R.environmentFrame;
                if (R.bRTEnvironment && !R.bInteriorScene && R.environmentFrame && age <= 2 &&
                    R.RTEnvironmentTex && (R.CameraEnvironment() || (reflections && R.fGameReflectionScale > 0.f)))
                {
                    out.Environment = R.RTEnvironmentTex->mD3DTexture;
                    std::memcpy(out.EnvironmentView, R.environmentView, sizeof(out.EnvironmentView));
                    out.EnvironmentView[3] = float(age + 1);
                }
                out.GlassReflection = reflections && R.fRTGlassBlend > 0.0f && R.RTGlassReflectionTex ? R.RTGlassReflectionTex->mD3DTexture : nullptr;
                // SSR traces against this lit, pre-fog scene. Share it with all DXR reflection hits so a hit
                // visible on screen has the same source colour on either side of the SSR/DXR transition.
                if (R.SSRHistoryTex && R.nSSRHistoryFrame == FrameHistory::Frame())
                    out.GlassSceneColor = R.SSRHistoryTex->mD3DTexture;
                out.Ssr = (reflections && R.SSREnabled() && R.bSSRTraceHalfValid && R.SSRTraceTex[1]) ? R.SSRTraceTex[1]->mD3DTexture : nullptr;
                out.Diffuse = R.mDiffuseRT ? R.mDiffuseRT->mD3DTexture : nullptr;
                out.HasBackground = !RenderSkip::bSkipRage3D;
                out.CoverageLayer = GpuGrass::CameraCoverage();
                if (R.decalFrame == FrameHistory::Frame()) out.DecalLayer = R.decalTex;
                else RenderSkip::decalReplays = 0;
                if (R.effectLayerFrame == FrameHistory::Frame() && RenderSkip::effectReplays && !RenderSkip::effectReplayFailed)
                    out.EffectLayer = R.effectLayerTex;
                else RenderSkip::effectReplays = 0;
                out.HudOverlay = (R.bRayTracingHudOverlay && R.bHudOverlayValid && R.HudOverlayTex) ? R.HudOverlayTex : nullptr;
                // High preserves the configured scene and sampling density. Scale the live
                // inputs only, so changing presets never overwrites the user's ini tuning.
                static auto qualityPref = FusionFixSettings.GetRef("PREF_RT_QUALITY");
                const int quality = qualityPref ? std::clamp(qualityPref->get(), 0, 3) : 2;
                constexpr float scaleByQuality[] = { 0.5f, 0.75f, 1.0f, 1.25f };
                const float qualityScale = scaleByQuality[quality];
                out.FastChecker = quality < 3 && R.bRTReflectionsFast;
                out.GlassRoughness = R.fRTGlassRoughness;
                out.FullRoughness = std::clamp(R.fRTReflectionsFullRoughness * qualityScale, 0.05f, 1.0f);
                out.SceneRadius = std::clamp(R.fRTReflectionsRadius * qualityScale, 25.0f, 600.0f);
                out.GlossCutoff = R.fSSRGlossCutoff;
                out.Wetness = R.fWetness;

                // Sun direction (Z-up world space) and sky colours from the game's cloud/sky shader parameters
                const auto& sunDir = rage::grmShaderInfo::getShaderParamData(R.CloudSunDirectionIdx);
                const auto& sunCol = rage::grmShaderInfo::getShaderParamData(R.CloudSunColorIdx);
                const auto& skyCol = rage::grmShaderInfo::getShaderParamData(R.CloudSkyColorIdx);
                const auto& sunsetCol = rage::grmShaderInfo::getShaderParamData(R.SunsetColorIdx);
                const float usedLen = std::sqrt(R.CloudLastUsedSun[0] * R.CloudLastUsedSun[0] +
                    R.CloudLastUsedSun[1] * R.CloudLastUsedSun[1] + R.CloudLastUsedSun[2] * R.CloudLastUsedSun[2]);
                // Only trust a complete snapshot from the directional draw.
                const bool hasGameLights = R.nGameLightsFrame && FrameHistory::Frame() - R.nGameLightsFrame <= 1u;
                if (hasGameLights)
                {
                    for (int i = 0; i < 3; ++i)
                    {
                        out.SunDirection[i] = R.GameDirLightDirection[i];
                        out.SunColor[i] = R.GameDirLightColor[i];
                        // Blend slight downward hemisphere delta (c38) into base ambient (c37)
                        out.AmbientColor[i] = (std::max)(0.02f, R.GameAmbient0[i] + R.GameAmbient1[i] * 0.15f);
                    }
                    out.SunIntensity = R.GameDirLightIntensity;
                    // Reconstruct hidden bodywork with the same directional and
                    // hemisphere constants as the visible deferred pass.
                    if (R.GameDirSpecular >= 0.f)
                    {
                        auto& paint = out.Paint;
                        for (int i = 0; i < 3; ++i)
                        {
                            paint.Ambient[i] = R.GameAmbient0[i];
                            paint.Hemisphere[i] = R.GameAmbient1[i];
                        }
                        paint.SpecularScale = 4.f * R.GameDirSpecular;
                        paint.SunGGX = R.GGXLightingEnabled() && R.fLightsGGX > 0.f ? R.fLightsGGXSun : 0.f;
                        paint.Gain = 0.5f * R.fLightsGGX;
                        paint.Fresnel = R.fLightsGGXFresnel;
                        const float stretch = 1.f + R.fLightsGGXStretch;
                        paint.StretchSquared = stretch * stretch;
                        paint.Peak = R.fLightsGGXMax;
                        static auto unclamp = FusionFixSettings.GetRef("PREF_UNCLAMPLIGHTING");
                        const bool linear = unclamp && unclamp->get();
                        paint.DiffuseScale = linear ? 1.f : 4.f / 3.f;
                        paint.DiffuseBias = linear ? 0.f : -1.f / 3.f;
                        paint.Valid = 1.f;
                    }
                }
                else if (usedLen > 1e-4f)
                {
                    out.SunDirection[0] = R.CloudLastUsedSun[0] / usedLen;
                    out.SunDirection[1] = R.CloudLastUsedSun[1] / usedLen;
                    out.SunDirection[2] = R.CloudLastUsedSun[2] / usedLen;
                }
                else if (sunDir.size() >= 3)
                {
                    // Sky SunDirection is Y-up; remap to GTA IV's Z-up world space (matching volumetricclouds.ixx)
                    const float sx = sunDir[0] * R.CloudSkyAxisSign[0];
                    const float sy = -sunDir[2] * R.CloudSkyAxisSign[1];
                    const float sz = sunDir[1];
                    const float len = std::sqrt(sx * sx + sy * sy + sz * sz);
                    if (len > 1e-4f)
                    {
                        out.SunDirection[0] = sx / len;
                        out.SunDirection[1] = sy / len;
                        out.SunDirection[2] = sz / len;
                    }
                }
                const float elev = std::clamp(out.SunDirection[2] * 4.0f, 0.0f, 1.0f);
                if (!hasGameLights && sunCol.size() >= 3)
                {
                    out.SunColor[0] = (std::max)(0.0f, sunCol[0]);
                    out.SunColor[1] = (std::max)(0.0f, sunCol[1]);
                    out.SunColor[2] = (std::max)(0.0f, sunCol[2]);
                    out.SunIntensity = elev * 4.5f;
                }
                if (skyCol.size() >= 3)
                {
                    out.SkyZenithColor[0] = (std::max)(0.02f, skyCol[0] * 1.8f);
                    out.SkyZenithColor[1] = (std::max)(0.02f, skyCol[1] * 1.8f);
                    out.SkyZenithColor[2] = (std::max)(0.03f, skyCol[2] * 1.8f);
                }
                if (sunsetCol.size() >= 3)
                {
                    out.SkyHorizonColor[0] = (std::max)(out.SkyZenithColor[0] * 0.85f, sunsetCol[0] * 1.8f);
                    out.SkyHorizonColor[1] = (std::max)(out.SkyZenithColor[1] * 0.85f, sunsetCol[1] * 1.8f);
                    out.SkyHorizonColor[2] = (std::max)(out.SkyZenithColor[2] * 0.85f, sunsetCol[2] * 1.8f);
                }
                else
                {
                    out.SkyHorizonColor[0] = out.SkyZenithColor[0] * 1.35f;
                    out.SkyHorizonColor[1] = out.SkyZenithColor[1] * 1.35f;
                    out.SkyHorizonColor[2] = out.SkyZenithColor[2] * 1.35f;
                }
                if (!hasGameLights)
                {
                    const float dayFloor = 0.05f + 0.25f * elev;
                    out.AmbientColor[0] = (std::max)(dayFloor, out.SkyZenithColor[0] * 0.75f);
                    out.AmbientColor[1] = (std::max)(dayFloor * 1.05f, out.SkyZenithColor[1] * 0.75f);
                    out.AmbientColor[2] = (std::max)(dayFloor * 1.15f, out.SkyZenithColor[2] * 0.75f);
                }
                return true;
            };
        Upscaler::NotifyRayTracingEvaluated = [](bool evaluated, uint32_t frame)
            {
                const bool valid = evaluated && Upscaler::HasReflectionCopy() && Upscaler::IsRayTracingReady && Upscaler::IsRayTracingReady();
                PostFxResources.bRTReflectionValid = valid;
                if (valid)
                    PostFxResources.nRTReflectionFrame = frame;
                PostFxResources.nRTGlassReflectionFrame = evaluated ? frame : 0;
            };
        TemporalAA::OnGBufferBeforeMotion = [](IDirect3DDevice9* device)
        {
            GpuGrass::Render(device, !RenderSkip::bSkipRage3D &&
                Upscaler::IndependentCameraActive && Upscaler::IndependentCameraActive());
        };
        TemporalAA::OnGBufferEnd = [](IDirect3DDevice9* device)
        {
            GpuGrass::RenderMotion(device);
            CopySceneDepth(device);
            BuildHiZ(device);
            RenderWetGround(device);
        };
        RenderScale::TraceDepth = [](const char* what, IDirect3DSurface9* depth, IDirect3DSurface9* target, DWORD flags)
        {
            if (SSRTrace::Active())
                SSRTrace::Line("render scale: %s %s, target %s%s", what, SSRTrace::SurfaceName(depth).c_str(), SSRTrace::SurfaceName(target).c_str(),
                               flags ? (std::string(", flags ") + std::to_string(flags)).c_str() : "");
        };
        // Dynamic resolution: the scene's targets were resized between frames; the temporal resources follow them, and
        // the G-buffer pointers are looked up again (the screen-space effects size themselves from the viewport)
        RenderScale::OnDynamicResize = [](uint32_t width, uint32_t height)
        {
            CreateScreenSpaceTargets(width, height);
            TemporalAA::ResizeResources(width, height);
            RefreshGBufferTargets();
        };

        initialized = true;
    }

    // At the end of the G-buffer pass (TemporalAA::OnGBufferEnd, the device state saved around it): this frame's
    // depth into SceneDepthTex. With FSR's render scale, _DEFERRED_GBUFFER_3_ read in the lighting phase, where the
    // game keeps it bound as its depth buffer, came out in whole steps of 1/255 or as another depth altogether (15 m,
    // 983 m and 0.35 m in a room 3 to 6 m deep), while temporal AA's motion vectors, read from it here, and the fog
    // pass's copy, made after lighting, held the right depths. SSR, SSGI, contact shadows and SSAO marched and tested
    // their histories against that.
    static void CopySceneDepth(IDirect3DDevice9* pDevice)
    {
        auto& R = PostFxResources;
        RefreshGBufferTargets();
        if (!pDevice || !R.SceneDepthSurf || !R.Blit_PS || !R.mDepthRT || !R.mDepthRT->mD3DTexture)
            return;
        ProfilerScope timed(pDevice, kProfDepthCopy);
        pDevice->SetRenderTarget(0, R.SceneDepthSurf);
        for (DWORD i = 1; i < 4; ++i)
            pDevice->SetRenderTarget(i, nullptr);
        pDevice->SetDepthStencilSurface(nullptr);
        static constexpr struct { D3DRENDERSTATETYPE state; DWORD value; } kStates[] =
        {
            { D3DRS_ZENABLE, FALSE }, { D3DRS_ZWRITEENABLE, FALSE }, { D3DRS_ALPHABLENDENABLE, FALSE }, { D3DRS_ALPHATESTENABLE, FALSE },
            { D3DRS_STENCILENABLE, FALSE }, { D3DRS_CULLMODE, D3DCULL_NONE }, { D3DRS_COLORWRITEENABLE, 0x0F },
            { D3DRS_SCISSORTESTENABLE, FALSE }, { D3DRS_SRGBWRITEENABLE, FALSE }, { D3DRS_FILLMODE, D3DFILL_SOLID },
            { D3DRS_CLIPPLANEENABLE, 0 }, { D3DRS_FOGENABLE, FALSE },
        };
        for (auto [state, value] : kStates)
            pDevice->SetRenderState(state, value);
        SetTextureBoth(pDevice, 0, R.mDepthRT->mD3DTexture);
        pDevice->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        pDevice->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
        pDevice->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
        pDevice->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
        pDevice->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
        pDevice->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
        BlitToTarget(pDevice, R.SceneDepthSurf);
        R.nSceneDepthFrame = FrameHistory::Frame();
        if (SSRTrace::Active())
        {
            const auto& camera = FrameHistory::Current();
            SSRTrace::DepthProbe(pDevice, "G-buffer end depth copy", R.SceneDepthTex->mD3DTexture, camera.Near, camera.Far);
        }
    }

    // Hi-Z for occlusion culling (occlusion.ixx), right after CopySceneDepth: the farthest depth of every 4 x 4 pixels of
    // the world into HiZTex[0], of every 4 x 4 of those into the next, until it's no wider than kHiZMaxWidth; the last
    // copied to system memory with an event query after it. A copy the GPU is done with goes to Occlusion::Publish,
    // oldest first. Nothing is waited for: with every copy still in flight, this frame has no grid.
    static void BuildHiZ(IDirect3DDevice9* pDevice)
    {
        auto& R = PostFxResources;
        if (!pDevice)
            return;
        for (;;)
        {
            PostFxResource::HiZReadback* oldest = nullptr;
            for (auto& r : R.HiZReadbacks)
                if (r.pending && (!oldest || r.frame < oldest->frame))
                    oldest = &r;
            if (!oldest)
                break;
            const HRESULT hr = oldest->query->GetData(nullptr, 0, 0);
            if (hr == S_FALSE)
                break;
            oldest->pending = false;
            D3DLOCKED_RECT locked = {};
            if (hr == S_OK && SUCCEEDED(oldest->memory->LockRect(&locked, nullptr, D3DLOCK_READONLY)))
            {
                Occlusion::Publish((const uint8_t*)locked.pBits, UINT(locked.Pitch), int(oldest->width), int(oldest->height),
                                   oldest->scaleU, oldest->scaleV, oldest->viewProjection, oldest->position, oldest->nearPlane,
                                   oldest->farPlane, oldest->frame);
                oldest->memory->UnlockRect();
            }
        }

        static bool failed = false;
        if (failed || !Occlusion::Enabled() || !R.HiZEffect || !R.SceneDepthTex || !R.SceneDepthTex->mD3DTexture || !R.SceneDepthSurf ||
            R.nSceneDepthFrame != FrameHistory::Frame() || !R.mMaterialIdRT || !R.mMaterialIdRT->mD3DTexture)
            return;
        const auto& camera = FrameHistory::Current();
        if (!camera.Valid || camera.Near <= 0.0f || camera.Far <= camera.Near)
            return;
        D3DSURFACE_DESC source = {};
        if (FAILED(R.SceneDepthSurf->GetDesc(&source)))
            return;

        // The levels and the copies, at this size
        if (!R.nHiZLevels || source.Width != R.nHiZSourceWidth || source.Height != R.nHiZSourceHeight)
        {
            R.ReleaseHiZ();
            auto real = RealDevice(pDevice);
            UINT w = source.Width, h = source.Height;
            int n = 0;
            bool ok = true;
            do
            {
                w = (w + 3) / 4;
                h = (h + 3) / 4;
                ok = SUCCEEDED(real->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_R32F, D3DPOOL_DEFAULT, &R.HiZTex[n], nullptr)) &&
                     SUCCEEDED(R.HiZTex[n]->GetSurfaceLevel(0, &R.HiZSurf[n]));
                R.HiZWidth[n] = w;
                R.HiZHeight[n] = h;
                ++n;
            } while (ok && w > UINT(R.kHiZMaxWidth) && n < R.kHiZLevels);
            for (auto& r : R.HiZReadbacks)
            {
                ok = ok && SUCCEEDED(real->CreateOffscreenPlainSurface(w, h, D3DFMT_R32F, D3DPOOL_SYSTEMMEM, &r.memory, nullptr)) &&
                     SUCCEEDED(real->CreateQuery(D3DQUERYTYPE_EVENT, &r.query));
            }
            FusionLog::Write("Occlusion", "Grid", "from the depth at %ux%u: %d levels, the last %ux%u read back%s\n", source.Width,
                             source.Height, n, w, h, ok ? "" : "; the targets, copies or queries could not be made, nothing is culled");
            if (!ok)
            {
                R.ReleaseHiZ();
                failed = true;
                return;
            }
            R.nHiZLevels = n;
            R.nHiZSourceWidth = source.Width;
            R.nHiZSourceHeight = source.Height;
        }
        PostFxResource::HiZReadback* slot = nullptr;
        for (auto& r : R.HiZReadbacks)
            if (!r.pending)
            {
                slot = &r;
                break;
            }
        if (!slot)
            return;

        ProfilerScope timed(pDevice, kProfHiZ);
        ID3DXEffect* effect = R.HiZEffect;
        // Saved besides what StateBackup keeps around OnGBufferEnd (the targets, the viewport, the render states)
        static constexpr DWORD kSlots = 2;
        static constexpr D3DSAMPLERSTATETYPE kSamplerStates[] = { D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV, D3DSAMP_MAGFILTER,
                                                                   D3DSAMP_MINFILTER, D3DSAMP_MIPFILTER, D3DSAMP_SRGBTEXTURE };
        IDirect3DBaseTexture9* oldTextures[kSlots] = {};
        DWORD savedSamplerStates[kSlots][std::size(kSamplerStates)] = {};
        for (DWORD s = 0; s < kSlots; ++s)
        {
            pDevice->GetTexture(s, &oldTextures[s]);
            for (size_t i = 0; i < std::size(kSamplerStates); ++i)
                pDevice->GetSamplerState(s, kSamplerStates[i], &savedSamplerStates[s][i]);
        }
        pDevice->GetPixelShaderConstantF(0, savedPSConsts, kPSConstCount);
        IDirect3DVertexShader9* oldVS = nullptr;
        IDirect3DVertexDeclaration9* oldDecl = nullptr;
        IDirect3DVertexBuffer9* oldVB = nullptr;
        UINT oldOffset = 0, oldStride = 0;
        DWORD oldFVF = 0;
        pDevice->GetVertexShader(&oldVS);
        pDevice->GetVertexDeclaration(&oldDecl);
        pDevice->GetStreamSource(0, &oldVB, &oldOffset, &oldStride);
        pDevice->GetFVF(&oldFVF);

        static constexpr struct { D3DRENDERSTATETYPE state; DWORD value; } kStates[] =
        {
            { D3DRS_ZENABLE, FALSE }, { D3DRS_ZWRITEENABLE, FALSE }, { D3DRS_ALPHABLENDENABLE, FALSE }, { D3DRS_ALPHATESTENABLE, FALSE },
            { D3DRS_STENCILENABLE, FALSE }, { D3DRS_CULLMODE, D3DCULL_NONE }, { D3DRS_COLORWRITEENABLE, 0x0F },
            { D3DRS_SCISSORTESTENABLE, FALSE }, { D3DRS_SRGBWRITEENABLE, FALSE }, { D3DRS_FILLMODE, D3DFILL_SOLID },
            { D3DRS_CLIPPLANEENABLE, 0 }, { D3DRS_FOGENABLE, FALSE },
        };
        for (auto [state, value] : kStates)
            pDevice->SetRenderState(state, value);
        for (DWORD i = 1; i < 4; ++i)
            pDevice->SetRenderTarget(i, nullptr);
        pDevice->SetDepthStencilSurface(nullptr);
        pDevice->SetVertexShader(nullptr);
        pDevice->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
        effect->SetFloat(effect->GetParameterByName(nullptr, "fNearPlane"), camera.Near);
        effect->SetFloat(effect->GetParameterByName(nullptr, "fFarDivNear"), camera.Far / camera.Near);
        effect->SetFloat(effect->GetParameterByName(nullptr, "fNothing"), 1.0e9f);
        effect->SetFloat(effect->GetParameterByName(nullptr, "fOccluders"), float(Occlusion::nOccluderCategories));

        for (int level = 0; level < R.nHiZLevels; ++level)
        {
            const bool first = level == 0;
            const float srcWidth = first ? float(source.Width) : float(R.HiZWidth[level - 1]);
            const float srcHeight = first ? float(source.Height) : float(R.HiZHeight[level - 1]);
            const float width = float(R.HiZWidth[level]), height = float(R.HiZHeight[level]);
            pDevice->SetRenderTarget(0, R.HiZSurf[level]);
            D3DVIEWPORT9 viewport = { 0, 0, R.HiZWidth[level], R.HiZHeight[level], 0.0f, 1.0f };
            pDevice->SetViewport(&viewport);
            const D3DXVECTOR4 srcSize(srcWidth, srcHeight, 0.0f, 0.0f);
            effect->SetVector(effect->GetParameterByName(nullptr, "vec2SrcSize"), &srcSize);
            UINT passes = 0;
            effect->SetTechnique(effect->GetTechniqueByName(first ? "First" : "Reduce"));
            effect->Begin(&passes, D3DXFX_DONOTSAVESTATE);
            effect->BeginPass(0);
            effect->CommitChanges();
            IDirect3DBaseTexture9* textures[kSlots] = { first ? (IDirect3DBaseTexture9*)R.SceneDepthTex->mD3DTexture : R.HiZTex[level - 1],
                                                        first ? (IDirect3DBaseTexture9*)R.mMaterialIdRT->mD3DTexture : nullptr };
            for (DWORD s = 0; s < kSlots; ++s)
            {
                SetTextureBoth(pDevice, s, textures[s]);
                SetSamplerStateBoth(pDevice, s, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
                SetSamplerStateBoth(pDevice, s, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
                SetSamplerStateBoth(pDevice, s, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
                SetSamplerStateBoth(pDevice, s, D3DSAMP_MINFILTER, D3DTEXF_POINT);
                SetSamplerStateBoth(pDevice, s, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
                SetSamplerStateBoth(pDevice, s, D3DSAMP_SRGBTEXTURE, FALSE);
            }
            BindEffectConstantsOnly(pDevice, effect);
            struct ScreenVertex { float x, y, z, rhw; float u, v; };
            const ScreenVertex quad[4] =
            {
                { -0.5f,         -0.5f,          0.0f, 1.0f, 0.0f, 0.0f },
                { -0.5f,         height - 0.5f,  0.0f, 1.0f, 0.0f, 1.0f },
                { width - 0.5f,  -0.5f,          0.0f, 1.0f, 1.0f, 0.0f },
                { width - 0.5f,  height - 0.5f,  0.0f, 1.0f, 1.0f, 1.0f },
            };
            pDevice->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(ScreenVertex));
            effect->EndPass();
            effect->End();
        }

        const int last = R.nHiZLevels - 1;
        if (SUCCEEDED(pDevice->GetRenderTargetData(R.HiZSurf[last], slot->memory)) && SUCCEEDED(slot->query->Issue(D3DISSUE_END)))
        {
            slot->pending = true;
            slot->frame = FrameHistory::Frame();
            slot->width = R.HiZWidth[last];
            slot->height = R.HiZHeight[last];
            // A texel of the last level covers 4^levels pixels of the depth
            const float pixels = float(1 << (2 * R.nHiZLevels));
            slot->scaleU = float(source.Width) / pixels;
            slot->scaleV = float(source.Height) / pixels;
            memcpy(slot->viewProjection, &camera.ViewProjectionNoJitter._11, sizeof(slot->viewProjection));
            D3DXMATRIX viewInverse;
            if (D3DXMatrixInverse(&viewInverse, nullptr, &camera.View))
            {
                slot->position[0] = viewInverse._41;
                slot->position[1] = viewInverse._42;
                slot->position[2] = viewInverse._43;
            }
            else
                slot->pending = false;
            slot->nearPlane = camera.Near;
            slot->farPlane = camera.Far;
        }

        for (DWORD s = 0; s < kSlots; ++s)
        {
            SetTextureBoth(pDevice, s, oldTextures[s]);
            SAFE_RELEASE(oldTextures[s]);
            for (size_t i = 0; i < std::size(kSamplerStates); ++i)
                SetSamplerStateBoth(pDevice, s, kSamplerStates[i], savedSamplerStates[s][i]);
        }
        pDevice->SetPixelShaderConstantF(0, savedPSConsts, kPSConstCount);
        pDevice->SetVertexShader(oldVS);
        pDevice->SetFVF(oldFVF);
        pDevice->SetVertexDeclaration(oldDecl);
        pDevice->SetStreamSource(0, oldVB, oldOffset, oldStride);
        SAFE_RELEASE(oldVS);
        SAFE_RELEASE(oldDecl);
        SAFE_RELEASE(oldVB);
    }

    // For the SSR trace, at the start of the lighting phase, before any FusionFix pass: what the game has on each
    // sampler and as its depth buffer.
    static void TraceLightingInputs(IDirect3DDevice9* pDevice)
    {
        auto& R = PostFxResources;
        if (!SSRTrace::Active() || !pDevice)
            return;
        std::string bound;
        for (DWORD slot = 0; slot < 16; ++slot)
        {
            IDirect3DBaseTexture9* tex = nullptr;
            pDevice->GetTexture(slot, &tex);
            if (tex)
                bound += " s" + std::to_string(slot) + "=" + SSRTrace::TextureName(tex);
            SAFE_RELEASE(tex);
        }
        IDirect3DSurface9* ds = nullptr;
        IDirect3DSurface9* rt0 = nullptr;
        pDevice->GetDepthStencilSurface(&ds);
        pDevice->GetRenderTarget(0, &rt0);
        IDirect3DSurface9* depthSurface = nullptr;
        if (R.mDepthRT && R.mDepthRT->mD3DTexture)
            R.mDepthRT->mD3DTexture->GetSurfaceLevel(0, &depthSurface);
        D3DSURFACE_DESC dsDesc = {}, rtDesc = {};
        if (ds)
            ds->GetDesc(&dsDesc);
        if (rt0)
            rt0->GetDesc(&rtDesc);
        SSRTrace::Line("lighting inputs: depth buffer %p %ux%u format %u%s, target %ux%u format %u;%s", static_cast<void*>(ds),
            dsDesc.Width, dsDesc.Height, unsigned(dsDesc.Format), ds && ds == depthSurface ? " (is _DEFERRED_GBUFFER_3_)" : "",
            rtDesc.Width, rtDesc.Height, unsigned(rtDesc.Format), bound.c_str());

        SAFE_RELEASE(depthSurface);
        SAFE_RELEASE(ds);
        SAFE_RELEASE(rt0);
    }

    // Copies the texture on s0 over all of the bound target 0 through Blit_PS, with a quad of its own. The fog pass's
    // own quad was drawn by the game's vertex shader, which RenderScale feeds the render size (globalScreenSize): on a
    // target of the screen size it covered the copy otherwise than the texture, and with FSR's render scale last
    // frame's depth sat elsewhere than this frame's, so every accumulation dropped its history on every pixel.
    static bool EnsureHudOverlayTargets(IDirect3DDevice9* pDevice, uint32_t w, uint32_t h)
    {
        auto& R = PostFxResources;
        if (!pDevice || !w || !h) return false;
        if (R.HudBeforeTex && R.HudAfterTex && R.HudOverlayTex && R.HudOverlayW == w && R.HudOverlayH == h && R.HudExtract_PS)
            return true;
        SAFE_RELEASE(R.HudBeforeTex);
        SAFE_RELEASE(R.HudAfterTex);
        SAFE_RELEASE(R.HudOverlayTex);
        R.HudOverlayW = R.HudOverlayH = 0;
        R.bHudBeforeCaptured = false;
        R.bHudOverlayValid = false;
        if (!R.HudExtract_PS)
        {
            static constexpr char kHudExtractAsm[] =
                "ps_2_0\n"
                "def c0, 1.0, 1.0, 1.0, 0.02\n"
                "def c1, 1.0, 0.0, 0.0, 0.0\n"
                "dcl t0.xy\n"
                "dcl_2d s0\n"
                "dcl_2d s1\n"
                "texld r0, t0, s0\n"
                "texld r1, t0, s1\n"
                "sub r2, r0, r1\n"
                "abs r2, r2\n"
                "dp3 r2.x, r2, c0\n"
                "sub r2.x, r2.x, c0.w\n"
                "cmp r0.w, r2.x, c1.x, c1.y\n"
                "mov oC0, r0\n";
            ID3DXBuffer* code = nullptr;
            ID3DXBuffer* errs = nullptr;
            if (SUCCEEDED(D3DXAssembleShader(kHudExtractAsm, UINT(sizeof(kHudExtractAsm) - 1), nullptr, nullptr, 0, &code, &errs)) && code)
                pDevice->CreatePixelShader(reinterpret_cast<const DWORD*>(code->GetBufferPointer()), &R.HudExtract_PS);
            SAFE_RELEASE(code);
            SAFE_RELEASE(errs);
            if (!R.HudExtract_PS) return false;
        }
        auto makeRt = [&](IDirect3DTexture9*& tex) -> bool
        {
            return SUCCEEDED(pDevice->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &tex, nullptr)) && tex;
        };
        if (!makeRt(R.HudBeforeTex) || !makeRt(R.HudAfterTex) || !makeRt(R.HudOverlayTex))
        {
            SAFE_RELEASE(R.HudBeforeTex);
            SAFE_RELEASE(R.HudAfterTex);
            SAFE_RELEASE(R.HudOverlayTex);
            return false;
        }
        R.HudOverlayW = w;
        R.HudOverlayH = h;
        return true;
    }

    static void CaptureHudBefore(IDirect3DDevice9* pDevice, IDirect3DSurface9* backBuffer)
    {
        auto& R = PostFxResources;
        if (!R.bRayTracingHudOverlay || bDeviceLost || !pDevice || !backBuffer) return;
        D3DSURFACE_DESC desc{};
        if (FAILED(backBuffer->GetDesc(&desc)) || !EnsureHudOverlayTargets(pDevice, desc.Width, desc.Height))
            return;
        IDirect3DSurface9* dst = nullptr;
        if (SUCCEEDED(R.HudBeforeTex->GetSurfaceLevel(0, &dst)) && dst)
        {
            R.bHudBeforeCaptured = SUCCEEDED(pDevice->StretchRect(backBuffer, nullptr, dst, nullptr, D3DTEXF_NONE));
            dst->Release();
        }
    }

    static void ExtractHudOverlay()
    {
        auto& R = PostFxResources;
        if (!R.bRayTracingHudOverlay || !R.bHudBeforeCaptured || bDeviceLost || !R.HudBeforeTex || !R.HudAfterTex || !R.HudOverlayTex || !R.HudExtract_PS)
            return;
        R.bHudBeforeCaptured = false;
        IDirect3DDevice9* pDevice = rage::grcDevice::GetD3DDevice();
        if (!pDevice) return;
        IDirect3DSurface9* backBuffer = nullptr;
        if (FAILED(pDevice->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer)) || !backBuffer)
            return;
        IDirect3DSurface9* afterSurf = nullptr;
        IDirect3DSurface9* overlaySurf = nullptr;
        if (SUCCEEDED(R.HudAfterTex->GetSurfaceLevel(0, &afterSurf)) && afterSurf &&
            SUCCEEDED(R.HudOverlayTex->GetSurfaceLevel(0, &overlaySurf)) && overlaySurf &&
            SUCCEEDED(pDevice->StretchRect(backBuffer, nullptr, afterSurf, nullptr, D3DTEXF_NONE)))
        {
            IDirect3DSurface9* prevRT = nullptr;
            IDirect3DSurface9* prevDS = nullptr;
            IDirect3DPixelShader9* prevPS = nullptr;
            IDirect3DVertexShader9* prevVS = nullptr;
            IDirect3DBaseTexture9* prevTex0 = nullptr;
            IDirect3DBaseTexture9* prevTex1 = nullptr;
            DWORD prevAlpha = 0, prevZ = 0, prevZW = 0, prevCull = 0;
            D3DVIEWPORT9 prevVP{};
            pDevice->GetRenderTarget(0, &prevRT);
            pDevice->GetDepthStencilSurface(&prevDS);
            pDevice->GetPixelShader(&prevPS);
            pDevice->GetVertexShader(&prevVS);
            pDevice->GetTexture(0, &prevTex0);
            pDevice->GetTexture(1, &prevTex1);
            pDevice->GetRenderState(D3DRS_ALPHABLENDENABLE, &prevAlpha);
            pDevice->GetRenderState(D3DRS_ZENABLE, &prevZ);
            pDevice->GetRenderState(D3DRS_ZWRITEENABLE, &prevZW);
            pDevice->GetRenderState(D3DRS_CULLMODE, &prevCull);
            pDevice->GetViewport(&prevVP);

            pDevice->SetRenderTarget(0, overlaySurf);
            pDevice->SetDepthStencilSurface(nullptr);
            pDevice->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
            pDevice->SetRenderState(D3DRS_ZENABLE, FALSE);
            pDevice->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
            pDevice->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
            SetTextureBoth(pDevice, 0, R.HudAfterTex);
            SetTextureBoth(pDevice, 1, R.HudBeforeTex);
            pDevice->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
            pDevice->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
            pDevice->SetSamplerState(1, D3DSAMP_MINFILTER, D3DTEXF_POINT);
            pDevice->SetSamplerState(1, D3DSAMP_MAGFILTER, D3DTEXF_POINT);

            SavedVertexInput savedVertexInput(pDevice);
            D3DVIEWPORT9 vp = { 0, 0, R.HudOverlayW, R.HudOverlayH, 0.0f, 1.0f };
            pDevice->SetViewport(&vp);
            pDevice->SetVertexShader(nullptr);
            pDevice->SetFVF(kScreenVertexFVF);
            pDevice->SetPixelShader(R.HudExtract_PS);
            ScreenQuad::Full(float(R.HudOverlayW), float(R.HudOverlayH)).Draw(pDevice);
            R.bHudOverlayValid = true;

            pDevice->SetRenderTarget(0, prevRT);
            pDevice->SetDepthStencilSurface(prevDS);
            pDevice->SetPixelShader(prevPS);
            pDevice->SetVertexShader(prevVS);
            SetTextureBoth(pDevice, 0, prevTex0);
            SetTextureBoth(pDevice, 1, prevTex1);
            pDevice->SetRenderState(D3DRS_ALPHABLENDENABLE, prevAlpha);
            pDevice->SetRenderState(D3DRS_ZENABLE, prevZ);
            pDevice->SetRenderState(D3DRS_ZWRITEENABLE, prevZW);
            pDevice->SetRenderState(D3DRS_CULLMODE, prevCull);
            pDevice->SetViewport(&prevVP);
            SAFE_RELEASE(prevRT);
            SAFE_RELEASE(prevDS);
            SAFE_RELEASE(prevPS);
            SAFE_RELEASE(prevVS);
            SAFE_RELEASE(prevTex0);
            SAFE_RELEASE(prevTex1);
        }
        SAFE_RELEASE(afterSurf);
        SAFE_RELEASE(overlaySurf);
        SAFE_RELEASE(backBuffer);
    }

    static void BlitToTarget(IDirect3DDevice9* pDevice, IDirect3DSurface9* target)
    {
        D3DSURFACE_DESC desc = {};
        if (!target || FAILED(target->GetDesc(&desc)))
            return;
        // DrawPrimitiveUP leaves stream 0 unbound, and the fog pass draws from it after the copies.
        IDirect3DVertexShader9* oldVS = nullptr;
        pDevice->GetVertexShader(&oldVS);
        SavedVertexInput savedVertexInput(pDevice);

        D3DVIEWPORT9 vp = { 0, 0, desc.Width, desc.Height, 0.0f, 1.0f };
        pDevice->SetViewport(&vp);
        pDevice->SetVertexShader(nullptr);
        pDevice->SetFVF(kScreenVertexFVF);
        const float w = float(desc.Width), h = float(desc.Height);
        const ScreenQuad quad = ScreenQuad::Full(w, h);
        pDevice->SetPixelShader(PostFxResources.Blit_PS);
        quad.Draw(pDevice);

        pDevice->SetVertexShader(oldVS);
        SAFE_RELEASE(oldVS);
    }

    static void NewFog()
    {
        RefreshGBufferTargets();
        IDirect3DDevice9* pDevice = rage::grcDevice::GetD3DDevice();
        ProfilerScope timed(pDevice, kProfFogPass);

        IDirect3DSurface9* prevSurface = nullptr;
        IDirect3DSurface9* prevDepthStencilSurface = nullptr;
        IDirect3DPixelShader9* prevPS = nullptr;

        IDirect3DBaseTexture9* prevTex[2] = { nullptr };

        // Previous sampler/render states
        DWORD prevMinFilter[2] = { D3DTEXF_NONE };
        DWORD prevMagFilter[2] = { D3DTEXF_NONE };
        DWORD prevMipFilter[2] = { D3DTEXF_NONE };
        DWORD prevAddressU[2] = { D3DTADDRESS_WRAP };
        DWORD prevAddressV[2] = { D3DTADDRESS_WRAP };

        // Store previous sampler states, renderstates, surfaces, textures, shaders
        pDevice->GetSamplerState(0, D3DSAMP_MINFILTER, &prevMinFilter[0]);
        pDevice->GetSamplerState(0, D3DSAMP_MAGFILTER, &prevMagFilter[0]);
        pDevice->GetSamplerState(0, D3DSAMP_MIPFILTER, &prevMipFilter[0]);
        pDevice->GetSamplerState(0, D3DSAMP_ADDRESSU, &prevAddressU[0]);
        pDevice->GetSamplerState(0, D3DSAMP_ADDRESSV, &prevAddressV[0]);

        pDevice->GetSamplerState(1, D3DSAMP_MINFILTER, &prevMinFilter[1]);
        pDevice->GetSamplerState(1, D3DSAMP_MAGFILTER, &prevMagFilter[1]);
        pDevice->GetSamplerState(1, D3DSAMP_MIPFILTER, &prevMipFilter[1]);
        pDevice->GetSamplerState(1, D3DSAMP_ADDRESSU, &prevAddressU[1]);
        pDevice->GetSamplerState(1, D3DSAMP_ADDRESSV, &prevAddressV[1]);

        pDevice->GetRenderTarget(0, &prevSurface);
        pDevice->GetDepthStencilSurface(&prevDepthStencilSurface);

        pDevice->GetTexture(0, &prevTex[0]);
        pDevice->GetTexture(1, &prevTex[1]);

        pDevice->GetPixelShader(&prevPS);

        {
            if (PostFxResources.PreAlphaDepthCopyRT)
            {
                PostFxResources.PreAlphaDepthCopyRT->mD3DTexture->GetSurfaceLevel(0, &PostFxResources.PreAlphaDepthSurface);

                // Blit depth to texture 
                if (PostFxResources.Blit_PS)
                {
                    if (PostFxResources.PreAlphaDepthSurface)
                    {
                        pDevice->SetRenderTarget(0, PostFxResources.PreAlphaDepthSurface);
                        pDevice->SetDepthStencilSurface(nullptr);

                        // _DEFERRED_GBUFFER_3_, bound here and not taken from what the game left on s0: whatever that
                        // was, last frame's depth disagreed with this one's everywhere and every accumulation (SSR, SSGI,
                        // contact shadows, GTAO) dropped its history on every pixel.
                        if (SSRTrace::Active())
                        {
                            IDirect3DBaseTexture9* bound = nullptr;
                            pDevice->GetTexture(0, &bound);
                            SSRTrace::Line("fog pass: depth copy, s0 held %s", SSRTrace::TextureName(bound).c_str());
                            SAFE_RELEASE(bound);
                        }
                        if (PostFxResources.mDepthRT && PostFxResources.mDepthRT->mD3DTexture)
                        {
                            SetTextureBoth(pDevice, 0, PostFxResources.mDepthRT->mD3DTexture);
                            SetSamplerStateBoth(pDevice, 0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
                            SetSamplerStateBoth(pDevice, 0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
                            SetSamplerStateBoth(pDevice, 0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
                        }

                        BlitToTarget(pDevice, PostFxResources.PreAlphaDepthSurface);

                        if (SSRTrace::Active())
                        {
                            const auto& camera = FrameHistory::Current();
                            SSRTrace::DepthProbe(pDevice, "fog depth", PostFxResources.mDepthRT ? PostFxResources.mDepthRT->mD3DTexture : nullptr,
                                                 camera.Near, camera.Far);
                            SSRTrace::DepthProbe(pDevice, "fog depth copy", PostFxResources.PreAlphaDepthCopyRT->mD3DTexture, camera.Near, camera.Far);
                        }
                        SetTextureBoth(pDevice, 0, prevTex[0]);
                        SetSamplerStateBoth(pDevice, 0, D3DSAMP_MINFILTER, prevMinFilter[0]);
                        SetSamplerStateBoth(pDevice, 0, D3DSAMP_MAGFILTER, prevMagFilter[0]);
                        SetSamplerStateBoth(pDevice, 0, D3DSAMP_MIPFILTER, prevMipFilter[0]);
                    }
                }
            }

            // The lit scene, sampler 1 of the fog pass: the volumetric clouds drawn into the game's own scene first, then
            // the light scattered under the skin if that runs, from a copy that has the clouds; the fog, the copy below
            // and SSR's history all take it. The other way round the clouds drew into the skin passes' own target, and
            // without temporal anti-aliasing the whole picture shook.
            IDirect3DBaseTexture9* scene = prevTex[1];
            const bool skipCaptures = PostFxResources.SkipReflectionCaptures();
            // The camera can reuse the host's sky from the existing HDR input.
            if (!skipCaptures || !RenderSkip::bSkipRage3D)
                RenderVolumetricClouds(pDevice, prevTex[1]);
            if (!skipCaptures)
            {
                ProfilerMark(pDevice, kProfSkin, true);
                if (auto skin = RenderSkinScattering(pDevice, prevTex[1]))
                    scene = skin;
                ProfilerMark(pDevice, kProfSkin, false);
            }

            if (PostFxResources.FullScreenTex_temp1)
            {
                // Get custom rendertarget D3D surfaces
                PostFxResources.FullScreenTex_temp1->mD3DTexture->GetSurfaceLevel(0, &PostFxResources.HDRFullScreenSurface);

                // Copy HDR fullscreen buffer at this stage to use it later in raindrop refraction shader
                if (PostFxResources.HDRFullScreenSurface && PostFxResources.Blit_PS)
                {
                    pDevice->SetSamplerState(0, D3DSAMP_MINFILTER, prevMinFilter[1]);
                    pDevice->SetSamplerState(0, D3DSAMP_MAGFILTER, prevMagFilter[1]);
                    pDevice->SetSamplerState(0, D3DSAMP_MIPFILTER, prevMipFilter[1]);
                    pDevice->SetSamplerState(0, D3DSAMP_ADDRESSU, prevAddressU[1]);
                    pDevice->SetSamplerState(0, D3DSAMP_ADDRESSV, prevAddressV[1]);

                    pDevice->SetRenderTarget(0, PostFxResources.HDRFullScreenSurface);
                    pDevice->SetDepthStencilSurface(nullptr);

                    SetTextureBoth(pDevice, 0, scene);

                    // Its own quad, as for the depth copy above: SSR's and SSGI's history is taken from this copy and
                    // read where last frame's depth copy is.
                    BlitToTarget(pDevice, PostFxResources.HDRFullScreenSurface);

                    pDevice->SetSamplerState(0, D3DSAMP_MINFILTER, prevMinFilter[0]);
                    pDevice->SetSamplerState(0, D3DSAMP_MAGFILTER, prevMagFilter[0]);
                    pDevice->SetSamplerState(0, D3DSAMP_MIPFILTER, prevMipFilter[0]);
                    pDevice->SetSamplerState(0, D3DSAMP_ADDRESSU, prevAddressU[0]);
                    pDevice->SetSamplerState(0, D3DSAMP_ADDRESSV, prevAddressV[0]);
                    SetTextureBoth(pDevice, 0, prevTex[0]);

                    if (PostFxResources.SkipReflectionCaptures())
                    {
                        // No pre-fog colour consumer. Do not replay forward draws
                        // into the last camera's history or report them as captured.
                        PostFxResources.bSSRHistorySuspended = true;
                        PostFxResources.bSSRHistoryThisFrame = false;
                        PostFxResources.nSSRHistoryFrame = 0;
                        RenderSkip::glassReplays = RenderSkip::tickerReplays = 0;
                        RenderSkip::lensReplays = RenderSkip::signalReplays = RenderSkip::sirenReplays = 0;
                    }
                    else if ((PostFxResources.SSREnabled() || PostFxResources.RTReflectionsEnabled() || PostFxResources.RTWaterFlags() || PostFxResources.SSGIEnabled()) && PostFxResources.SSRHistorySurf && PostFxResources.SSRSurf)
                    {
                        D3DVIEWPORT9 vpBeforeCapture;
                        pDevice->GetViewport(&vpBeforeCapture);

                        pDevice->SetRenderTarget(0, PostFxResources.SSRSurf);
                        const bool captured = SUCCEEDED(pDevice->StretchRect(PostFxResources.HDRFullScreenSurface,
                            nullptr, PostFxResources.SSRHistorySurf, nullptr, D3DTEXF_NONE));
                        pDevice->SetRenderTarget(0, PostFxResources.HDRFullScreenSurface);
                        RenderSkip::glassReplays = 0;
                        RenderSkip::tickerReplays = RenderSkip::lensReplays = RenderSkip::signalReplays = RenderSkip::sirenReplays = 0;
                        PostFxResources.bSSRHistorySuspended = !captured;
                        PostFxResources.bSSRHistoryThisFrame = captured;
                        SSRTrace::Line("fog pass: history %s", captured ? "copied" : "copy failed");
                        PostFxResources.nSSRHistoryFrame = captured ? FrameHistory::Frame() : 0;

                        pDevice->SetViewport(&vpBeforeCapture);
                    }
                }
            }

            // Restore fog pass
            if (prevPS)
            {
                if (prevSurface)
                {
                    pDevice->SetRenderTarget(0, prevSurface);
                    pDevice->SetDepthStencilSurface(prevDepthStencilSurface);

                    pDevice->SetPixelShader(prevPS);

                    SetTextureBoth(pDevice, 1, scene);
                    // The air the fog pass and the forward shaders after it look through
                    AerialPerspectiveBind(pDevice);
                    ProfilerMark(pDevice, kProfFog, true);
                    hbDrawPrimitivePostFX.fun();
                    ProfilerMark(pDevice, kProfFog, false);
                    SetTextureBoth(pDevice, 1, prevTex[1]);
                }
            }
        }

        SAFE_RELEASE(PostFxResources.PreAlphaDepthSurface);
        SAFE_RELEASE(PostFxResources.HDRFullScreenSurface);

        SAFE_RELEASE(prevSurface);
        SAFE_RELEASE(prevDepthStencilSurface);

        SAFE_RELEASE(prevTex[0]);
        SAFE_RELEASE(prevTex[1]);

        SAFE_RELEASE(prevPS);
    }

    static void NewPostFX()
    {
        ProfilerNextFrame(rage::grcDevice::GetD3DDevice());

        // The game's own post processing without the scene, e.g. while the render targets are recreated
        if (!PostFxResources.mFullScreenRT || !PostFxResources.mFullScreenRT->mD3DTexture)
        {
            hbDrawPrimitivePostFX.fun();
            return;
        }

        IDirect3DPixelShader9* oldps = 0;
        IDirect3DVertexShader9* oldvs = 0;
        IDirect3DDevice9* pDevice = rage::grcDevice::GetD3DDevice();

        // get textures
        // if(PostFxResources.mNormalRT->mD3DTexture == nullptr)
        //     return;
        // PostFxResources.NormalTex = PostFxResources.mNormalRT->mD3DTexture;
        PostFxResources.DiffuseTex = PostFxResources.mDiffuseRT->mD3DTexture;
        PostFxResources.SpecularTex = PostFxResources.mSpecularRT->mD3DTexture;
        // PostFxResources.StencilTex = PostFxResources.mStencilRT->mD3DTexture;
        // PostFxResources.BloomTex = PostFxResources.mBloomRT->mD3DTexture;
        // PostFxResources.CurrentLumTex = PostFxResources.mCurrentLum->mD3DTexture;
        PostFxResources.DepthTex = PostFxResources.mDepthRT->mD3DTexture;
        // if (PostFxResources.mCascadeAtlasRT)
        //     PostFxResources.CascadeAtlasTex = PostFxResources.mCascadeAtlasRT->mD3DTexture;

        PostFxResources.FullScreenTex = PostFxResources.mFullScreenRT->mD3DTexture;
        PostFxResources.HalfScreenTex = PostFxResources.mHalfScreenRT->mD3DTexture;
        // PostFxResources.pQuarterHDRTex = PostFxResources.mQuarterScreenRT->mD3DTexture;

        // get surfaces
        PostFxResources.FullScreenTex->GetSurfaceLevel(0, &PostFxResources.FullScreenSurface);

        PostFxResources.FullScreenTex_temp1->mD3DTexture->GetSurfaceLevel(0, &PostFxResources.FullScreenSurface_temp1);
        PostFxResources.FullScreenTex_temp2->mD3DTexture->GetSurfaceLevel(0, &PostFxResources.FullScreenSurface_temp2);
        PostFxResources.edgesTex->mD3DTexture->GetSurfaceLevel(0, &PostFxResources.edgesSurf);
        PostFxResources.blendTex->mD3DTexture->GetSurfaceLevel(0, &PostFxResources.blendSurf);

        PostFxResources.FullScreenDownsampleTex->mD3DTexture->GetSurfaceLevel(0, &PostFxResources.FullScreenDownsampleSurf);
        PostFxResources.FullScreenDownsampleTex2->mD3DTexture->GetSurfaceLevel(0, &PostFxResources.FullScreenDownsampleSurf2);

        // if (PostFxResources.CascadeAtlasTex)
        //     PostFxResources.CascadeAtlasTex->GetSurfaceLevel(0, &PostFxResources.CascadeAtlasSurf);
        //PostFxResources.pShadowBlurTex1->mD3DTexture->GetSurfaceLevel(0, &PostFxResources.pShadowBlurSurf1);
        //PostFxResources.pShadowBlurTex2->mD3DTexture->GetSurfaceLevel(0, &PostFxResources.pShadowBlurSurf2);

        pDevice->GetRenderTarget(0, &PostFxResources.backBuffer);
        FrameGeneration::OnPostProcessing();
        pDevice->GetPixelShader(&oldps);
        pDevice->GetVertexShader(&oldvs);

        saveRenderState();

        pDevice->SetSamplerState(2, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);

        // new 
        {
            ProfilerScope timed(pDevice, kProfPost);
            PostFx3(pDevice, oldps, oldvs);
        }

        restoreRenderState();

        // restore
        pDevice->SetPixelShader(oldps);
        pDevice->SetVertexShader(oldvs);
        pDevice->SetRenderTarget(0, PostFxResources.backBuffer);

        // release
        SAFE_RELEASE(oldps);
        SAFE_RELEASE(oldvs);

        SAFE_RELEASE(last_VertexDecl);
        SAFE_RELEASE(last_VertexBuffer);

        SAFE_RELEASE(PostFxResources.backBuffer);
        SAFE_RELEASE(PostFxResources.FullScreenSurface_temp1);
        SAFE_RELEASE(PostFxResources.FullScreenSurface_temp2);
        SAFE_RELEASE(PostFxResources.FullScreenDownsampleSurf);
        SAFE_RELEASE(PostFxResources.FullScreenDownsampleSurf2);
        SAFE_RELEASE(PostFxResources.edgesSurf);
        SAFE_RELEASE(PostFxResources.blendSurf);
        // SAFE_RELEASE(PostFxResources.CascadeAtlasSurf);

        SAFE_RELEASE(PostFxResources.FullScreenSurface);

        //SAFE_RELEASE(PostFxResources.pShadowBlurSurf1);
        //SAFE_RELEASE(PostFxResources.pShadowBlurSurf2);

        PostFxResources.renderTargetTex = nullptr;
        PostFxResources.textureRead = nullptr;
        PostFxResources.renderTargetSurf = nullptr;
        PostFxResources.surfaceRead = nullptr;
    }

    static HRESULT PostFx3(LPDIRECT3DDEVICE9 pDevice, IDirect3DPixelShader9* pShader, IDirect3DVertexShader9* vShader)
    {
        auto currGrcViewport = rage::GetCurrentViewport();

        HRESULT hr = S_FALSE;

        DWORD OldSampler = 0;

        // save render state between post processing steps, 
        // in general each step expects the environment as the game 
        // leaves it at the time post processing is used, 
        // each step works individually from each other
        for (int i = 0; i < PostfxTextureCount; i++)
        {
            pDevice->GetTexture(i, &PostFxResources.prePostFx[i]);
            pDevice->GetSamplerState(i, D3DSAMP_MAGFILTER, &PostFxResources.Samplers[i]);
        }

        // main postfx passes
        {
            if (PostFxResources.FullScreenTex_temp1 && PostFxResources.FullScreenTex /*&& PostFxResources.aoTex*/)
            {
                PostFxResources.renderTargetTex = PostFxResources.FullScreenTex_temp1->mD3DTexture;

                PostFxResources.textureRead = PostFxResources.FullScreenTex;
                PostFxResources.surfaceRead = PostFxResources.FullScreenSurface;

                PostFxResources.renderTargetTex = PostFxResources.FullScreenTex_temp1->mD3DTexture;
                PostFxResources.renderTargetSurf = PostFxResources.FullScreenSurface_temp1;

                // ready for new post processing?
                if (PostFxResources.backBuffer && PostFxResources.renderTargetSurf && PostFxResources.surfaceRead)
                {
                    //if(PostFxResources.UseSSAO && PostFxResources.SSAO_gen_ps && PostFxResources.SSAO_blend_ps && PostFxResources.pShadowBlurSurf1 && PostFxResources.pShadowBlurSurf2) {
                    //
                    //    pDevice->SetPixelShader(PostFxResources.SSAO_gen_ps);
                    //    vec4[1] = PostFxResources.AoDistance;
                    //
                    //    //SetTextureBoth(pDevice, 2, 0);
                    //    pDevice->SetRenderTarget(0, PostFxResources.pShadowBlurSurf1);
                    //    //SetTextureBoth(pDevice, 2, PostFxResources.textureRead);
                    //    pDevice->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 2);
                    //    SetTextureBoth(pDevice, 3, 0);
                    //
                    //    pDevice->SetPixelShader(PostFxResources.DeferredShadowBlurCircle_ps);
                    //    pDevice->SetRenderTarget(0, PostFxResources.pShadowBlurSurf2);
                    //    SetTextureBoth(pDevice, 11, PostFxResources.pShadowBlurTex1->mD3DTexture);
                    //    pDevice->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 2);
                    //
                    //    SetTextureBoth(pDevice, 11, 0);
                    //
                    //    pDevice->SetPixelShader(PostFxResources.SSAO_blend_ps);
                    //    pDevice->SetRenderTarget(0, PostFxResources.renderTargetSurf);
                    //    SetTextureBoth(pDevice, 2, PostFxResources.textureRead);
                    //    SetTextureBoth(pDevice, 3, PostFxResources.pShadowBlurTex2->mD3DTexture);
                    //    pDevice->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 2);
                    //    PostFxResources.swapbuffers();
                    //    SetTextureBoth(pDevice, 2, PostFxResources.textureRead);
                    //    SetTextureBoth(pDevice, 3, PostFxResources.prePostFx[3]);
                    //    pDevice->SetPixelShader(pShader);
                    //}

                    // Temporal anti-aliasing resolves the HDR scene before everything else. Normally ResolveScene did
                    // it before the game computed bloom and exposure.
                    if (TemporalAA::NeedsSceneResolve() && !TemporalAA::IsSceneResolved() && !RenderScale::IsActive())
                    {
                        ProfilerScope timed(pDevice, kProfPostTAA);
                        auto source = FilterStippleBeforeResolve(PostFxResources.textureRead);
                        if (TemporalAA::Resolve(pDevice, source, PostFxResources.renderTargetTex, PostFxResources.renderTargetSurf))
                        {
                            PostFxResources.swapbuffers();
                            pDevice->SetPixelShader(pShader);
                        }
                        else if (source != PostFxResources.textureRead)
                            TemporalAA::KeepStipple(PostFxResources.textureRead);
                    }

                    if (PostFxResources.useStippleFilter && PostFxResources.stipple_filter_ps && !TemporalAA::IsStippleFiltered())
                    {
                        ProfilerScope timed(pDevice, kProfPostStipple);
                        pDevice->SetPixelShader(PostFxResources.stipple_filter_ps);
                        pDevice->SetRenderTarget(0, PostFxResources.renderTargetSurf);
                        SetTextureBoth(pDevice, 2, PostFxResources.textureRead);
                        pDevice->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 2);
                        PostFxResources.swapbuffers();
                        pDevice->SetPixelShader(pShader);
                    }

                    static auto dof = FusionFixSettings.GetRef("PREF_TCYC_DOF");
                    if (dof->get() > FusionFixSettings.DofText.eCutscenesOnly || (dof->get() == FusionFixSettings.DofText.eCutscenesOnly && CCutsceneManager::IsRunning()) || shouldModifyMapMenuBackground())
                    {
                        if (PostFxResources.dof_blur_ps && PostFxResources.depth_of_field_tent_ps && PostFxResources.dof_coc_ps)
                        {
                            if (PostFxResources.FullScreenDownsampleSurf && PostFxResources.FullScreenDownsampleSurf2)
                            {
                                ProfilerScope timed(pDevice, kProfPostDOF);
                                pDevice->SetSamplerState(8, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
                                pDevice->SetSamplerState(8, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
                                pDevice->SetSamplerState(8, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
                                pDevice->SetSamplerState(2, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);

                                pDevice->SetPixelShader(PostFxResources.dof_blur_ps);
                                pDevice->SetRenderTarget(0, PostFxResources.FullScreenDownsampleSurf);
                                SetTextureBoth(pDevice, 8, PostFxResources.HalfScreenTex);
                                pDevice->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 2);

                                pDevice->SetPixelShader(PostFxResources.depth_of_field_tent_ps);
                                pDevice->SetRenderTarget(0, PostFxResources.FullScreenDownsampleSurf2);
                                SetTextureBoth(pDevice, 8, PostFxResources.FullScreenDownsampleTex->mD3DTexture);
                                pDevice->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 2);

                                pDevice->SetPixelShader(PostFxResources.dof_coc_ps);
                                pDevice->SetRenderTarget(0, PostFxResources.renderTargetSurf);
                                if (PostFxResources.bEnablePreAlphaDepth)
                                    SetTextureBoth(pDevice, 1, PostDepth());
                                SetTextureBoth(pDevice, 2, PostFxResources.textureRead);
                                SetTextureBoth(pDevice, 8, PostFxResources.FullScreenDownsampleTex2->mD3DTexture);
                                pDevice->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 2);
                                PostFxResources.swapbuffers();

                                pDevice->SetPixelShader(pShader);
                            }
                        }
                    }

                    static auto refSunShafts = FusionFixSettings.GetRef("PREF_SUNSHAFTS");
                    // Nothing to add with the timecycle's shafts at 0 and no flare of a sun above the horizon (as at
                    // night): the four half and full size passes, 0.6 ms on an iGPU, drew nothing into the frame.
                    // In standalone DXR / Path Tracing views the DX12 renderer draws its own sun disc and volumetric
                    // godrays, so skip the D3D9 sun flare/shafts overlay (which otherwise draws a second sun).
                    static auto refSunFlare = FusionFixSettings.GetRef("PREF_SUN_FLARE");
                    const bool dxrSceneView = Upscaler::RayReflectionView.load() >= RayTracingSceneProtocol::SceneView;
                    const bool flareSeen = !dxrSceneView && refSunFlare && refSunFlare->get() && !(RenderSkip::SunElevation() < 0.0f);
                    if (!dxrSceneView && refSunShafts->get() && (CTimeCycleExt::GetSSIntensity() > 0.0f || flareSeen))
                    {
                        // 2 passes at half res
                        if (PostFxResources.SSPrepass_PS && PostFxResources.SSDraw_PS)
                        {
                            if (PostFxResources.FullScreenDownsampleSurf && PostFxResources.FullScreenDownsampleSurf2)
                            {
                                ProfilerScope timed(pDevice, kProfPostSunShafts);
                                pDevice->SetSamplerState(2, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
                                pDevice->SetSamplerState(8, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
                                pDevice->SetSamplerState(8, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
                                pDevice->SetSamplerState(8, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
                                pDevice->SetSamplerState(11, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
                                pDevice->SetSamplerState(11, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
                                pDevice->SetSamplerState(11, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
                                pDevice->SetSamplerState(13, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
                                pDevice->SetSamplerState(13, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
                                pDevice->SetSamplerState(13, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);

                                // crop around sun position
                                pDevice->SetPixelShader(PostFxResources.SSPrepass_PS);
                                pDevice->SetRenderTarget(0, PostFxResources.FullScreenDownsampleSurf);
                                if (PostFxResources.bEnablePreAlphaDepth)
                                    SetTextureBoth(pDevice, 1, PostDepth());
                                SetTextureBoth(pDevice, 2, PostFxResources.textureRead);
                                SetTextureBoth(pDevice, 13, PostFxResources.DiffuseTex);
                                pDevice->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 2);

                                // sample sunshafts from a cropped texture
                                pDevice->SetPixelShader(PostFxResources.SSDraw_PS);
                                pDevice->SetRenderTarget(0, PostFxResources.FullScreenDownsampleSurf2);
                                SetTextureBoth(pDevice, 11, PostFxResources.FullScreenDownsampleTex->mD3DTexture);
                                pDevice->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 2);

                                // second sunshafts pass
                                pDevice->SetPixelShader(PostFxResources.SSDraw_PS);
                                pDevice->SetRenderTarget(0, PostFxResources.FullScreenDownsampleSurf);
                                SetTextureBoth(pDevice, 11, PostFxResources.FullScreenDownsampleTex2->mD3DTexture);
                                pDevice->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 2);

                                // add sunshafts to screen, with the sun flare placed by the view projection without jitter
                                {
                                    // c207: the sun's place on the screen (xy) and 1 (z) when the camera is known, else the
                                    // shader projects the sun with the game's matrix, jitter and all
                                    float flare[4] = {};
                                    if (TemporalAA::CurrentCamera.Valid)
                                    {
                                        auto& m = TemporalAA::CurrentCamera.ViewProjectionNoJitter.m;
                                        float clip[4];
                                        for (int j = 0; j < 4; ++j)
                                            clip[j] = static_cast<float>(SunDirectionWorld[0] * m[0][j] + SunDirectionWorld[1] * m[1][j] + SunDirectionWorld[2] * m[2][j]);
                                        if (clip[3] > 1e-6f)
                                        {
                                            flare[0] = clip[0] / clip[3] * 0.5f + 0.5f;
                                            flare[1] = -clip[1] / clip[3] * 0.5f + 0.5f;
                                            flare[2] = 1.0f;
                                        }
                                        else
                                            flare[2] = -1.0f; // behind the camera
                                    }
                                    pDevice->SetPixelShaderConstantF(207, flare, 1);
                                }
                                pDevice->SetPixelShader(PostFxResources.SSAdd_PS);
                                pDevice->SetRenderTarget(0, PostFxResources.renderTargetSurf);
                                SetTextureBoth(pDevice, 2, PostFxResources.textureRead);
                                SetTextureBoth(pDevice, 11, PostFxResources.FullScreenDownsampleTex->mD3DTexture);

                                pDevice->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 2);
                                PostFxResources.swapbuffers();

                                pDevice->SetPixelShader(pShader);
                            }
                        }
                    }

                    // The sharpening reads the frame from FullScreenTex_temp2: without anti-aliasing of
                    // its own the game's post processing draws it there
                    // With frame generation the frames are sharpened as they are shown instead (SharpenShownFrame)
                    const bool sharpenNow = IsSharpeningActive() && !(PostFxResources.CASMasked_PS && FrameGeneration::DefersSharpening());
                    const bool sharpenFromTemp2 = !IsPostFxAA() && sharpenNow;

                    // game postfx
                    {
                        ProfilerScope timed(pDevice, kProfPostGame);
                        for (int i = 0; i < 4; i++)
                        {
                            SetTextureBoth(pDevice, i, PostFxResources.prePostFx[i]);
                            pDevice->SetSamplerState(i, D3DSAMP_MAGFILTER, PostFxResources.Samplers[i]);
                        }

                        if (IsPostFxAA() || sharpenFromTemp2)
                            pDevice->SetRenderTarget(0, PostFxResources.FullScreenSurface_temp2);
                        else
                            pDevice->SetRenderTarget(0, PostFxResources.backBuffer);

                        if (PostFxResources.bEnablePreAlphaDepth)
                            SetTextureBoth(pDevice, 1, PostDepth());
                        SetTextureBoth(pDevice, 2, PostFxResources.textureRead);
                        pDevice->Clear(0, 0, D3DCLEAR_TARGET, 0, 0, 0);

                        pDevice->SetPixelShader(pShader);
                        pDevice->SetVertexShader(vShader);
                        //hr = pDevice->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 2);
                        hbDrawPrimitivePostFX.fun();
                        // if(UsePostFxAA->get() > FusionFixSettings.AntialiasingText.eMO_OFF)
                        //     PostFxResources.swapbuffers();
                    }

                    // Anti aliasing
                    if (IsPostFxAA())
                    {
                        ProfilerScope timed(pDevice, kProfPostAA);
                        // FXAA
                        if ((UsePostFxAA->get() == FusionFixSettings.AntialiasingText.eFXAA) && PostFxResources.FxaaPS)
                        {
                            pDevice->SetPixelShader(PostFxResources.FxaaPS);

                            // pDevice->SetRenderTarget(0, PostFxResources.renderTargetSurf);
                            pDevice->SetRenderTarget(0, PostFxResources.backBuffer);

                            SetTextureBoth(pDevice, 2, PostFxResources.FullScreenTex_temp2->mD3DTexture);
                            // SetTextureBoth(pDevice, 2, PostFxResources.textureRead);

                            hr = pDevice->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 2);
                            pDevice->SetPixelShader(pShader);
                        }

                        // SMAA
                        if (UsePostFxAA->get() == FusionFixSettings.AntialiasingText.eSMAA &&
                           PostFxResources.SMAA_EdgeDetection && PostFxResources.SMAA_BlendingWeightsCalculation && PostFxResources.SMAA_NeighborhoodBlending &&
                           PostFxResources.SMAA_EdgeDetectionVS && PostFxResources.SMAA_BlendingWeightsCalculationVS && PostFxResources.SMAA_NeighborhoodBlendingVS &&
                           PostFxResources.SMAA_areaTex && PostFxResources.SMAA_searchTex && PostFxResources.edgesTex && PostFxResources.blendTex
                           )
                        {
                            // The sampler states of the game's five samplers, each one restored to its own value afterwards
                            // (one shared value left them all alike before; D3D9on12 rejects such sampler addressing)
                            static constexpr D3DSAMPLERSTATETYPE smaaSamplerStates[] = {
                                D3DSAMP_MINFILTER, D3DSAMP_MAGFILTER, D3DSAMP_MIPFILTER,
                                D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV, D3DSAMP_ADDRESSW
                            };
                            DWORD oldSamplers[5][std::size(smaaSamplerStates)]{};
                            bool gotSamplers[5][std::size(smaaSamplerStates)]{};
                            for (DWORD sampler = 0; sampler < 5; ++sampler)
                                for (size_t state = 0; state < std::size(smaaSamplerStates); ++state)
                                    gotSamplers[sampler][state] = SUCCEEDED(pDevice->GetSamplerState(sampler, smaaSamplerStates[state], &oldSamplers[sampler][state]));
                            DWORD oldSrgbTexture = 0;
                            DWORD oldSrgbWrite = 0;
                            auto gotSrgbTexture = SUCCEEDED(pDevice->GetSamplerState(0, D3DSAMP_SRGBTEXTURE, &oldSrgbTexture));
                            auto gotSrgbWrite = SUCCEEDED(pDevice->GetRenderState(D3DRS_SRGBWRITEENABLE, &oldSrgbWrite));

                            // colorTex / colorGammaTex
                            pDevice->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
                            pDevice->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
                            pDevice->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_POINT);
                            pDevice->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
                            pDevice->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
                            pDevice->SetSamplerState(0, D3DSAMP_ADDRESSW, D3DTADDRESS_WRAP);

                            // edgesTex
                            pDevice->SetSamplerState(1, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
                            pDevice->SetSamplerState(1, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
                            pDevice->SetSamplerState(1, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
                            pDevice->SetSamplerState(1, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
                            pDevice->SetSamplerState(1, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
                            pDevice->SetSamplerState(1, D3DSAMP_ADDRESSW, D3DTADDRESS_WRAP);

                            // blendTex
                            pDevice->SetSamplerState(4, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
                            pDevice->SetSamplerState(4, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
                            pDevice->SetSamplerState(4, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
                            pDevice->SetSamplerState(4, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
                            pDevice->SetSamplerState(4, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
                            pDevice->SetSamplerState(4, D3DSAMP_ADDRESSW, D3DTADDRESS_WRAP);

                            // areaTex
                            pDevice->SetSamplerState(2, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
                            pDevice->SetSamplerState(2, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
                            pDevice->SetSamplerState(2, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
                            pDevice->SetSamplerState(2, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
                            pDevice->SetSamplerState(2, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
                            pDevice->SetSamplerState(2, D3DSAMP_ADDRESSW, D3DTADDRESS_CLAMP);

                            // searchTex
                            pDevice->SetSamplerState(3, D3DSAMP_MINFILTER, D3DTEXF_POINT);
                            pDevice->SetSamplerState(3, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
                            pDevice->SetSamplerState(3, D3DSAMP_MIPFILTER, D3DTEXF_POINT);
                            pDevice->SetSamplerState(3, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
                            pDevice->SetSamplerState(3, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
                            pDevice->SetSamplerState(3, D3DSAMP_ADDRESSW, D3DTADDRESS_CLAMP);

                            // SMAA_EdgeDetection
                            pDevice->SetPixelShader(PostFxResources.SMAA_EdgeDetection);
                            pDevice->SetVertexShader(PostFxResources.SMAA_EdgeDetectionVS);
                            pDevice->SetRenderTarget(0, PostFxResources.edgesSurf);
                            SetTextureBoth(pDevice, 0, PostFxResources.FullScreenTex_temp2->mD3DTexture);
                            pDevice->Clear(0, 0, D3DCLEAR_TARGET, 0, 0, 0);
                            pDevice->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 2);

                            // SMAA_BlendingWeightsCalculation
                            pDevice->SetPixelShader(PostFxResources.SMAA_BlendingWeightsCalculation);
                            pDevice->SetVertexShader(PostFxResources.SMAA_BlendingWeightsCalculationVS);
                            pDevice->SetRenderTarget(0, PostFxResources.blendSurf);
                            SetTextureBoth(pDevice, 1, PostFxResources.edgesTex->mD3DTexture);
                            SetTextureBoth(pDevice, 2, PostFxResources.SMAA_areaTex);
                            SetTextureBoth(pDevice, 3, PostFxResources.SMAA_searchTex);
                            pDevice->Clear(0, 0, D3DCLEAR_TARGET, 0, 0, 0);
                            pDevice->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 2);

                            // SMAA_NeighborhoodBlending
                            pDevice->SetPixelShader(PostFxResources.SMAA_NeighborhoodBlending);
                            pDevice->SetVertexShader(PostFxResources.SMAA_NeighborhoodBlendingVS);

                            // pDevice->SetRenderTarget(0, PostFxResources.renderTargetSurf);
                            pDevice->SetRenderTarget(0, PostFxResources.backBuffer);

                            SetTextureBoth(pDevice, 0, PostFxResources.FullScreenTex_temp2->mD3DTexture);
                            SetTextureBoth(pDevice, 4, PostFxResources.blendTex->mD3DTexture);

                            pDevice->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, 1);
                            pDevice->SetRenderState(D3DRS_SRGBWRITEENABLE, 1);

                            pDevice->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 2);

                            if (gotSrgbTexture)
                                pDevice->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, oldSrgbTexture);
                            if (gotSrgbWrite)
                                pDevice->SetRenderState(D3DRS_SRGBWRITEENABLE, oldSrgbWrite);

                            for (DWORD sampler = 0; sampler < 5; ++sampler)
                                for (size_t state = 0; state < std::size(smaaSamplerStates); ++state)
                                    if (gotSamplers[sampler][state])
                                        pDevice->SetSamplerState(sampler, smaaSamplerStates[state], oldSamplers[sampler][state]);

                            SetTextureBoth(pDevice, 0, PostFxResources.prePostFx[0]);
                            SetTextureBoth(pDevice, 1, PostFxResources.prePostFx[1]);
                            SetTextureBoth(pDevice, 2, PostFxResources.FullScreenTex_temp2->mD3DTexture);
                            SetTextureBoth(pDevice, 3, PostFxResources.prePostFx[3]);
                            SetTextureBoth(pDevice, 4, PostFxResources.prePostFx[4]);
                            pDevice->SetPixelShader(pShader);
                            pDevice->SetVertexShader(vShader);
                        }
                    }

                    if (sharpenNow)
                        ApplySharpening(pDevice, pShader, vShader, sharpenFromTemp2);
                    FrameGeneration::CaptureHudLess(pDevice, PostFxResources.backBuffer);
                    CaptureHudBefore(pDevice, PostFxResources.backBuffer);

                    for (int i = 0; i < PostfxTextureCount; i++)
                    {
                        SetTextureBoth(pDevice, i, PostFxResources.prePostFx[i]);
                        pDevice->SetSamplerState(i, D3DSAMP_MAGFILTER, PostFxResources.Samplers[i]);
                        SAFE_RELEASE(PostFxResources.prePostFx[i]);
                    }
                    return S_OK;
                }

                for (int i = 0; i < PostfxTextureCount; i++)
                {
                    SetTextureBoth(pDevice, i, PostFxResources.prePostFx[i]);
                    pDevice->SetSamplerState(i, D3DSAMP_MAGFILTER, PostFxResources.Samplers[i]);
                    SAFE_RELEASE(PostFxResources.prePostFx[i]);
                }
                return S_FALSE;
            }
        }

        for (int i = 0; i < PostfxTextureCount; i++)
        {
            SetTextureBoth(pDevice, i, PostFxResources.prePostFx[i]);
            pDevice->SetSamplerState(i, D3DSAMP_MAGFILTER, PostFxResources.Samplers[i]);
            SAFE_RELEASE(PostFxResources.prePostFx[i]);
        }
        return S_FALSE;
    }

    // Which part of the game's lighting is being drawn, for the profiler: 0 none, 1 the sun and
    // ambient, 2 the lamps, 3 the light shafts. It only moves on, so a part the game skips leaves
    // the one before running, and 0 closes whatever is open.
    static inline int nLightingStage = 0;
    static inline uint32_t skippedLampFrame = 0;
    static void SetLightingStage(IDirect3DDevice9* pDevice, int stage)
    {
        static constexpr int kSections[] = { -1, kProfLightSun, kProfLightLocal, kProfLightShafts };
        if (stage != 0 && stage <= nLightingStage)
            return;
        if (nLightingStage > 0)
            ProfilerMark(pDevice, kSections[nLightingStage], false);
        RenderSkip::pSkipLightVolume = nullptr;
        nLightingStage = stage;
        if (stage > 0)
            ProfilerMark(pDevice, kSections[stage], true);
    }

    static inline SafetyHookInline shWaterRender{};
    static void __cdecl WaterRenderHook(int a1)
    {
        auto& R = PostFxResources;
        SetWaterRainRings();
        auto pProfileDevice = rage::grcDevice::GetD3DDevice();
        ProfilerScope timedWater(pProfileDevice, kProfWaterAll);
        // The game renders water for other views too, into targets of other sizes: each call
        // took two full screen copies and a full screen pass, and a target of another size
        // had both mask copies released and created again, even with no water on screen.
        // Only the main scene's water gets reflections, once a frame.
        // Nor while the last answer of RenderSkip's water query (WaterReflectionWhenSeen, a frame or few old) saw no
        // water: the game draws it whenever it is near, behind the houses too, and the copies and the pass over the
        // whole screen took 1-1.5 ms on an iGPU in a street with no water in sight.
        const bool rtWater = TemporalAA::UsesRayTracingBridge() && R.RTWaterFlags();
        const bool mainScene = !bDeviceLost && !R.SkipReflectionCaptures() &&
                               ((R.SSREnabled() && R.fSSRWaterIntensity > 0.0f) || rtWater) && R.SSREffect &&
                               !R.bWaterDoneThisFrame &&
                               (rtWater ? RenderSkip::ShouldCaptureWater() : RenderSkip::WaterPixelsSeen() != 0) &&
                               RenderTargetIsScreenSized();
        R.bWaterMaskCaptured = mainScene && CopyRenderTargetToWaterMask(0);
        ProfilerMark(pProfileDevice, kProfWaterGame, true);
        // The water seen, for WaterReflectionWhenSeen: the game's own draws alone
        const uint32_t beforeWater = RenderSkip::DrawCount();
        RenderSkip::BeginWaterQuery();
        shWaterRender.unsafe_ccall<void>(a1);
        RenderSkip::EndWaterQuery();
        ProfilerMark(pProfileDevice, kProfWaterGame, false);
        // Visibility can lag a camera cut. If this call submitted no draws,
        // skip the second copy and leave a later water call eligible.
        if (mainScene && (!rtWater || !beforeWater || RenderSkip::DrawCount() != beforeWater))
        {
            auto pDevice = rage::grcDevice::GetD3DDevice();
            ProfilerMark(pDevice, kProfWater, true);
            RenderWaterReflections();
            ProfilerMark(pDevice, kProfWater, false);
            R.bWaterDoneThisFrame = true;
        }
        R.bWaterMaskCaptured = false;
    }

    static inline thread_local bool bInsteadDrawPrimitiveFog = false;
    static inline injector::hook_back<void(__fastcall*)(void*, void*, int, int, int)> hbDrawCallFog;
    static void __fastcall DrawCallFog(void* _this, void* edx, int a2, int a3, int a4)
    {
        bInsteadDrawPrimitiveFog = true;
        hbDrawCallFog.fun(_this, edx, a2, a3, a4);
        bInsteadDrawPrimitiveFog = false;
    }

    static inline thread_local bool bInsteadDrawPrimitivePostFX = false;
    static inline injector::hook_back<void(__fastcall*)(void*, void*, int, int, int)> hbDrawCallPostFX;
    static void __fastcall DrawCallPostFX(void* _this, void* edx, int a2, int a3, int a4)
    {
        UnbindGlassReflections();
        if (auto pDevice = rage::grcDevice::GetD3DDevice(); pDevice && !bDeviceLost)
            SetGlassInsideTint(pDevice, false);
        bInsteadDrawPrimitivePostFX = true;
        hbDrawCallPostFX.fun(_this, edx, a2, a3, a4);
        bInsteadDrawPrimitivePostFX = false;
        if (!bDeviceLost)
            DrawSSRDebugOverlay();
        SSRTrace::Tick();
        TickIniReload();
    }

    // Ctrl+Shift+F10 (IniReload): the live settings (ReadLiveIni) read again, and the cloud values the shadows use
    // added to GTAIV.EFLC.FusionFix.PostFx.log next to the plugin.
    static void OnIniReload(CIniReader& iniReader)
    {
        {
            auto& R = PostFxResources;
            const bool profiling = PostFxProfiler::bEnabled;
            R.ReadLiveIni(iniReader);
            // A mark between the profiler's blocks, the next of which holds only frames with what was read.
            if (profiling && PostFxProfiler::bEnabled)
            {
                ResetProfilerSums();
                FusionLog::Block log("PostFx", "Profiler");
                log.Printf("Ctrl+Shift+F10: the ini read again, the next block starts afresh\n");
            }
            // The cloud values the shadows were cast with, to tune CloudShadowsCoverage by.
            if (FusionLog::Block log("PostFx", "CloudShadows"); true)
            {
                log.Printf("threshold %.4f  bias %.4f  thickness %.4f  (%s)  coverage %+.3f  strength %.2f\n", R.fCloudLastThreshold,
                        R.fCloudLastBias, R.fCloudLastThickness, R.bCloudLastFromGame ? "the game's" : "fallback, the sky not drawn yet",
                        R.fCloudShadowsCoverage, R.fCloudShadows);
                const auto& top = rage::grmShaderInfo::getShaderParamData(R.CloudColorIdx);
                const auto& sunset = rage::grmShaderInfo::getShaderParamData(R.SunsetColorIdx);
                const auto& sunDir = rage::grmShaderInfo::getShaderParamData(R.CloudSunDirectionIdx);
                const auto& sky = rage::grmShaderInfo::getShaderParamData(R.CloudSkyColorIdx);
                const auto& moon = rage::grmShaderInfo::getShaderParamData(R.CloudMoonPositionIdx);
                const float* k = R.CloudShadowConsts;
                log.Component("DXR");
                log.Printf("volume fog %u, light boost %.2f, aerial extinction %.6f\n",
                    unsigned((R.RTFeatureFlags() & RayTracingSceneProtocol::ReflectionFlags::Fog) != 0),
                    R.fRTVolumeLightBoost, AerialExtinction());
                log.Printf("directional draw frame %u now %u, sun %.3f %.3f %.3f, RGB %.3f %.3f %.3f x %.3f, spec %.3f\n",
                    R.nGameLightsFrame, FrameHistory::Frame(), R.GameDirLightDirection[0], R.GameDirLightDirection[1],
                    R.GameDirLightDirection[2], R.GameDirLightColor[0], R.GameDirLightColor[1], R.GameDirLightColor[2],
                    R.GameDirLightIntensity, R.GameDirSpecular);
                log.Component("Clouds");
                log.Printf("clouds lit from %.3f %.3f %.3f; the sky's sun %.3f %.3f %.3f; the game's light %.3f %.3f %.3f (frame %u, now %u); sky axis signs %+.0f %+.0f\n",
                        R.CloudLastUsedSun[0], R.CloudLastUsedSun[1], R.CloudLastUsedSun[2], R.CloudLastSkySun[0], R.CloudLastSkySun[1],
                        R.CloudLastSkySun[2], R.CloudLightDir[0], R.CloudLightDir[1], R.CloudLightDir[2], R.nCloudLightFrame, FrameHistory::Frame(),
                        R.CloudSkyAxisSign[0], R.CloudSkyAxisSign[1]);
                log.Printf("clouds: density %.4f, absorption %.2f x %.2f, translucency %.2f, detail %.2f, shade %.2f, sky match %.2f x %.2f\n",
                        R.fVolumetricCloudsDensity * R.Cloud.density, R.fVolumetricCloudsAbsorption, R.Cloud.absorption,
                        R.fVolumetricCloudsTranslucency * R.Cloud.translucency, R.fVolumetricCloudsDetail * R.Cloud.detail,
                        R.fVolumetricCloudsShade, R.fVolumetricCloudsSkyMatch, R.Cloud.skyMatch);
                log.Printf("clouds drawn with lit %.2f %.2f %.2f, shade %.2f %.2f %.2f, ceiling %.2f; lit by the %s at %.2f; sky clamp %.2f %.2f %.2f; volumetric fog %d; sky HDR %d; sky match %.2f; debug %d\n",
                        R.CloudLastLit[0], R.CloudLastLit[1], R.CloudLastLit[2], R.CloudLastShade[0], R.CloudLastShade[1], R.CloudLastShade[2],
                        R.CloudLastCeiling, R.bCloudLastMoonlit ? "moon" : "sun", R.CloudLastLightStrength, R.CloudLastClamp[0], R.CloudLastClamp[1], R.CloudLastClamp[2],
                        [] { static auto fog = FusionFixSettings.GetRef("PREF_VOLUMETRICFOG"); return fog ? fog->get() : -1; }(), int(bSkyHDR), R.fVolumetricCloudsSkyMatch, R.VolumetricCloudsDebug());
                log.Component("CloudShadows");
                log.Printf("shadow constants: c197 %.3f %.3f %.1f %.6f  c198 %.3f %.3f %.3f %.3f  c199 %.3f %.3f  noise %s, %s after the lights  debug %d\n",
                        k[0], k[1], k[2], k[3], k[4], k[5], k[6], k[7], k[8], k[9], R.CloudNoiseTexture ? "made" : "missing",
                        R.bCloudNoiseSurvived ? "still bound" : "gone", R.CloudShadowsDebug());
                log.Printf("s12 before the shadows: srgb %lu  max mip %lu  min filter %lu  lod bias %.3f\n",
                        static_cast<unsigned long>(R.CloudSamplerBefore[0]), static_cast<unsigned long>(R.CloudSamplerBefore[1]),
                        static_cast<unsigned long>(R.CloudSamplerBefore[2]), std::bit_cast<float>(R.CloudSamplerBefore[3]));
                log.Component("GGX");
                log.Printf("GGX lights: %u headlights among %u lights drawn since the last log\n", R.nLightGGXHeadlights, R.nLightGGXLights);
                R.nLightGGXHeadlights = 0;
                R.nLightGGXLights = 0;
                log.Component("SSR");
                log.Printf("the game's reflection scale c39.w %.4f, SSR on car bodies x %.4f (SSRVehicleUnits %.2f)\n", R.fGameReflectionScale,
                        R.VehicleReflectionScale(), R.fSSRVehicleUnits);
                log.Printf("headlight glints: %s; effect %s (hr 0x%08lX); %u headlights drawn; their intensity %.3f to %.3f, outer cone %.3f to %.3f\n",
                        R.szGlintsStatus, R.HeadlightGlintsEffect ? "built" : "missing", static_cast<unsigned long>(R.hrHeadlightGlintsEffect),
                        R.nGlintsLastLights, R.GlintsLastIntensity[0], R.GlintsLastIntensity[1], R.GlintsLastCone[0], R.GlintsLastCone[1]);
                log.Component("VehicleBoxShadows");
                log.Printf("vehicle box shadows: %s, hook %s; since the last log %u frames drawn with their boxes, %u without, %u lights shaded with boxes; light size %.2f, rounding %.2f, from car lights %d, with slots %d, size %.2f %.2f %.2f of the bounds, follow light %.2f, low light narrow %.2f\n",
                        R.VehicleBoxShadowsEnabled() ? "on" : "off", VehicleBoxShadows::lightListBuilt ? "installed" : "missing",
                        VehicleBoxShadows::framesMatched.exchange(0), VehicleBoxShadows::framesUnmatched.exchange(0), VehicleBoxShadows::lightsWithBoxes.exchange(0),
                        R.fVehicleBoxShadowLightSize, R.fVehicleBoxShadowRounding, int(R.bVehicleBoxShadowsFromCarLights), int(R.bVehicleBoxShadowsWithSlots),
                        R.fVehicleBoxShadowScale[0], R.fVehicleBoxShadowScale[1], R.fVehicleBoxShadowScale[2], R.fVehicleBoxShadowFollowLight,
                        R.fVehicleBoxShadowLowLightNarrow);
                log.Printf("ped capsule shadows: %s, %u people shaded by lights since the last log; radius %.2f, height %.2f, foot %.2f below the position; the player by bones %s, by %u lights\n",
                        R.bPedCapsuleShadows ? "on" : "off", VehicleBoxShadows::pedsWithShadows.exchange(0),
                        R.fPedCapsuleRadius, R.fPedCapsuleHeight, R.fPedCapsuleFootBelow, R.bPedBoneShadows ? "on" : "off",
                        VehicleBoxShadows::bodiesWithShadows.exchange(0));
                log.Printf("prop shape shadows: %s, %u shapes given to lights since the last log; up to %d a light, within %.0f m\n",
                        R.bPropShapeShadows ? "on" : "off", VehicleBoxShadows::propsWithShadows.exchange(0),
                        R.nPropShapesPerLight, R.fPropShapeDistance);
                log.Printf("slot maps drawn without their lamp's boxed cars %u, cars left out %u\n",
                        VehicleBoxShadows::mapsWithoutBoxed.exchange(0), VehicleBoxShadows::carsLeftOut.exchange(0));
                {
                    const auto& l = VehicleBoxShadows::lastLowLight;
                    log.Printf("%u times a lamp no higher than a car's roof was left without its box; the last at %.1f %.1f %.1f, %.2f m above the box's bottom: type %d, flags 0x%X, radius %.1f, intensity %.2f, shadow key 0x%08X, cache %d\n",
                            VehicleBoxShadows::lowLights.exchange(0), l.mPosition.x, l.mPosition.y, l.mPosition.z, VehicleBoxShadows::lastLowHeight,
                            int(l.mType), l.mFlags, l.mRadius, l.mIntensity, uint32_t(l.mCastShadows), l.mShadowCacheIndex);
                }
                {
                    const auto& b = VehicleBoxShadows::nearestBounds;
                    const auto& x = VehicleBoxShadows::nearestBox;
                    log.Printf("nearest car %.1f m away: model bounds %.2f %.2f %.2f to %.2f %.2f %.2f (x right, y forward, z up); box half length %.2f, width %.2f, height %.2f, middle %.2f above its position\n",
                            VehicleBoxShadows::nearestDistance, b[0], b[1], b[2], b[3], b[4], b[5], x[0], x[1], x[2], x[3]);
                }
                log.Component("CloudReflections");
                log.Printf("clouds in reflections: %s; %u reflection map and %u water reflection skies since the last log; viewport %lu,%lu %lux%lu of a %ux%u target\n",
                        R.szCloudsReflectionStatus, R.nCloudReflectionCalls, R.nCloudWaterReflectionCalls, R.CloudReflectionViewport.X, R.CloudReflectionViewport.Y,
                        R.CloudReflectionViewport.Width, R.CloudReflectionViewport.Height, R.CloudReflectionTarget[0], R.CloudReflectionTarget[1]);
                R.nCloudReflectionCalls = 0;
                R.nCloudWaterReflectionCalls = 0;
                log.Component("WaterRings");
                log.Printf("water rings: c178 %.2f %.1f %.3f %.3f; %u water draws since the last log; SSR on the water %s\n",
                        R.WaterRingsLast[0], R.WaterRingsLast[1], R.WaterRingsLast[2], R.WaterRingsLast[3], R.nWaterRingDraws,
                        R.nWaterSsrSurface < 0 ? "not drawn" : R.nWaterSsrSurface ? "had the wave texture" : "had no wave texture (flat, no rings)");
                R.nWaterRingDraws = 0;
                log.Component("RTWater");
                log.Printf("DXR water modes 0x%X, last plane %.3f (%s), guide captures %u, skipped or failed captures %u since the last log\n",
                    R.RTWaterFlags(), R.lastWaterPlane, R.usedLocalWaterLevel ? "local" : "global", R.waterGuideCaptures, R.waterGuideFailures);
                R.waterGuideCaptures = R.waterGuideFailures = 0;
                log.Component("WetGround");
                log.Printf("wet ground: %s; effect %s (hr 0x%08lX); wetness %.3f, rain %.3f, materials 0x%02X, debug %d\n",
                        R.szWetGroundStatus, R.WetGroundEffect ? "built" : "missing", static_cast<unsigned long>(R.hrWetGroundEffect), R.fWetness,
                        CWeather::Rain ? *CWeather::Rain : -1.0f, unsigned(R.nWetGroundMaterials), R.WetGroundDebug());
                log.Component("Clouds");
                log.Printf("volumetric clouds: %s; effect %s (hr 0x%08lX); shadows follow them %d; HDRExposure %.3f; CloudColor %.3f %.3f %.3f; "
                             "SunsetColor %.3f %.3f %.3f; CloudInscatteringRange %.3f; SunDirection %.3f %.3f %.3f; SkyColor %.3f %.3f %.3f; MoonPosition %.3f %.3f %.3f\n",
                        R.szCloudsStatus, R.CloudsEffect ? "built" : "missing", static_cast<unsigned long>(R.hrCloudsEffect), int(R.VolumetricCloudsOn()),
                        rage::grmShaderInfo::getShaderParamData(R.CloudExposureIdx)[0], top[0], top[1], top[2], sunset[0], sunset[1], sunset[2],
                        rage::grmShaderInfo::getShaderParamData(R.CloudInscatteringIdx)[0], sunDir[0], sunDir[1], sunDir[2],
                        sky[0], sky[1], sky[2], moon[0], moon[1], moon[2]);
                log.Component("PbrSky");
                log.Printf("physical sky: %s; effect %s (hr 0x%08lX); share %.2f, sun height %.3f, haze %.2f; tables for haze %.2f, view drawn frame %u of %u; skies drawn %u\n",
                        R.szPbrSkyStatus, R.SkyEffect ? "built" : "missing", static_cast<unsigned long>(R.hrSkyEffect), R.fPbrSkyLastStrength,
                        R.fPbrSkyLastSunHeight, R.fPbrSkyLastHaze, R.fSkyTablesHaze, unsigned(R.nSkyViewFrame), unsigned(FrameHistory::Frame()),
                        unsigned(R.nPbrSkyDraws));
                log.Printf("physical sky in the clouds: share %.2f, table times %.2f on screen, sun hue %.2f %.2f %.2f\n",
                        R.CloudLastPbrShare, R.CloudLastSkyUnits, R.CloudLastSunHue[0], R.CloudLastSunHue[1], R.CloudLastSunHue[2]);
                log.Printf("physical sky in the fog: share %.2f, aerial perspective %.2f (level %d%s), table times %.2f on screen, haze %.2f\n",
                        R.fAerialLastShare, R.fAerialLastStrength, R.AerialPerspectiveLevel(), R.AerialPerspectiveDebug() ? ", debug x25" : "",
                        R.fAerialLastUnits, R.fAerialLastHaze);
                // The game's weather by name, and the cloud layer it gives, so a screenshot can be
                // matched to its weather.
                {
                    static const char* kWeatherNames[8] = { "EXTRASUNNY", "SUNNY", "SUNNY_WINDY", "CLOUDY", "RAIN", "DRIZZLE", "FOGGY", "LIGHTNING" };
                    auto name = [](const auto* type) {
                        const auto value = type ? static_cast<uint32_t>(*type) : 99u;
                        return value < 8 ? kWeatherNames[value] : "?";
                    };
                    const float k = CWeather::InterpolationValue ? *CWeather::InterpolationValue : 0.0f;
                    const auto& c = R.Cloud;
                    log.Printf("weather %s -> %s at %.2f; cloud layer: cover %.2f, base %.0f m, thickness %.0f m, sheet %.2f, wind %.2f\n",
                            name(CWeather::OldWeatherType), name(CWeather::NewWeatherType), k, c.coverage, c.base, c.thickness, c.stratus, c.wind);
                }
            }
        }
    }

    // Once a frame, from the post fx pass, which runs in the pause menu too: Ctrl+Shift+F10 reads the ini again
    // (IniReload), Ctrl+Shift+F9 moves the clouds somewhere else.
    static void TickIniReload()
    {
        IniReload::Poll();

        // Ctrl+Shift+F9: the clouds start somewhere else, as at a new game (a new place on the
        // map, a new phase of its morph and of the billows), to look at other skies without
        // restarting. The accumulation starts over, so the old clouds do not linger.
        static bool reseedWasDown = false;
        const bool reseed = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_SHIFT) & 0x8000) &&
            (GetAsyncKeyState(VK_F9) & 0x8000);
        if (reseed && !reseedWasDown)
        {
            auto& R = PostFxResources;
            R.bCloudDriftSeeded = false;
            R.nCloudAccumFrame = 0;
            MessageBeep(MB_OK);
        }
        reseedWasDown = reseed;
    }

    // The first pass of the game's post processing downsamples the scene for bloom and exposure
    static inline thread_local bool bInsteadDrawPrimitiveDownsample = false;
    static inline injector::hook_back<void(__fastcall*)(void*, void*, int, int, int)> hbDrawCallDownsample;
    static void __fastcall DrawCallDownsample(void* _this, void* edx, int a2, int a3, int a4)
    {
        // Before the game binds FullScreenCopy and computes its texel size for the downsample
        UpscaleScene();
        bInsteadDrawPrimitiveDownsample = true;
        hbDrawCallDownsample.fun(_this, edx, a2, a3, a4);
        bInsteadDrawPrimitiveDownsample = false;
    }

    // Depth of field, sun shafts and the game's post processing read the depth after the resolve: averaged over the
    // jitter when temporal anti-aliasing has it, which keeps their edges still
    static IDirect3DTexture9* PostDepth()
    {
        if (auto steady = TemporalAA::GetSteadyDepth())
            return steady;
        return PostFxResources.PreAlphaDepthCopyRT->mD3DTexture;
    }

    // With temporal anti-aliasing, DLAA or FSR the stipple filter runs before them, on the scene at the render size,
    // instead of in the post processing after them. Returns what the resolve reads: the filtered copy, or the scene
    // when the filter did not run. A scene nothing resolved takes the copy with TemporalAA::KeepStipple.
    static IDirect3DTexture9* FilterStippleBeforeResolve(IDirect3DTexture9* scene)
    {
        if (TemporalAA::GetMode() == TemporalAA::Mode::Off || !PostFxResources.useStippleFilter || !PostFxResources.stipple_filter_ps)
            return scene;
        auto filtered = TemporalAA::FilterStipple(scene, PostFxResources.stipple_filter_ps);
        return filtered ? filtered : scene;
    }

    // Render scale: from here on FullScreenCopy is a texture of the screen size, with the scene upscaled by DLSS
    // or FSR, or stretched when neither runs
    static void UpscaleScene()
    {
        if (!RenderScale::IsActive() || !PostFxResources.FullScreenTex_temp1 || !PostFxResources.FullScreenTex_temp1->mD3DTexture)
            return;

        auto pDevice = rage::grcDevice::GetD3DDevice();
        ProfilerScope timed(pDevice, kProfResolve);
        IDirect3DTexture9* scene = nullptr;
        IDirect3DSurface9* sceneSurface = nullptr;
        IDirect3DSurface9* output = nullptr;
        if (!RenderScale::BeginPost(pDevice, scene, sceneSurface, output))
            return;
        // The scene at the render size is not read past here: the filtered copy stands in for it
        auto source = FilterStippleBeforeResolve(scene);

        // DLSS and FSR write straight into the full size texture
        IDirect3DTexture9* outputTexture = nullptr;
        output->GetContainer(__uuidof(IDirect3DTexture9), reinterpret_cast<void**>(&outputTexture));

        auto mode = TemporalAA::GetMode();
        if (!outputTexture || (mode != TemporalAA::Mode::DLAA && mode != TemporalAA::Mode::FSR) ||
            !TemporalAA::Resolve(pDevice, source, outputTexture, output))
        {
            IDirect3DSurface9* sourceSurface = nullptr;
            if (SUCCEEDED(source->GetSurfaceLevel(0, &sourceSurface)) && sourceSurface)
                pDevice->StretchRect(sourceSurface, nullptr, output, nullptr, D3DTEXF_LINEAR);
            SAFE_RELEASE(sourceSurface);
        }
        SAFE_RELEASE(outputTexture);
    }

    // Temporal anti-aliasing resolves the scene before the game computes bloom from it, which would otherwise
    // follow the jitter. The result goes back into the scene copy that the game and PostFx3 read.
    static void ResolveScene()
    {
        // With the render scale UpscaleScene did it, on the scene at the render size
        if (!TemporalAA::NeedsSceneResolve() || TemporalAA::IsSceneResolved() || RenderScale::IsActive())
            return;
        if (!PostFxResources.mFullScreenRT || !PostFxResources.mFullScreenRT->mD3DTexture ||
            !PostFxResources.FullScreenTex_temp1 || !PostFxResources.FullScreenTex_temp1->mD3DTexture)
            return;

        auto pDevice = rage::grcDevice::GetD3DDevice();
        ProfilerScope timed(pDevice, kProfResolve);
        auto scene = PostFxResources.mFullScreenRT->mD3DTexture;
        auto resolved = PostFxResources.FullScreenTex_temp1->mD3DTexture;
        IDirect3DSurface9* sceneSurface = nullptr;
        IDirect3DSurface9* resolvedSurface = nullptr;
        scene->GetSurfaceLevel(0, &sceneSurface);
        resolved->GetSurfaceLevel(0, &resolvedSurface);
        auto source = FilterStippleBeforeResolve(scene);
        // The helper copies inputs before writing outputs. Only the local TAA pass
        // needs a separate target when its input is the scene itself.
        auto mode = TemporalAA::GetMode();
        const bool directOutput = mode != TemporalAA::Mode::TAA;
        bool direct = sceneSurface && (source != scene || directOutput) && TemporalAA::Resolve(pDevice, source, scene, sceneSurface);
        if (!direct && source != scene)
            TemporalAA::KeepStipple(scene);
        else if (!direct && sceneSurface && resolvedSurface && TemporalAA::Resolve(pDevice, scene, resolved, resolvedSurface))
            pDevice->StretchRect(resolvedSurface, nullptr, sceneSurface, nullptr, D3DTEXF_POINT);
        SAFE_RELEASE(resolvedSurface);
        SAFE_RELEASE(sceneSurface);
    }

    static inline injector::hook_back<void(__stdcall*)()> hbDrawPrimitivePostFX;
    static void __stdcall DrawPrimitivePostFX()
    {
        if (bInsteadDrawPrimitiveFog)
        {
            bInsteadDrawPrimitiveFog = false;
            // Do not initialize shaders, RTs etc. here or we get a device reset error for some reason
            if (!bDeviceLost)
            {
                NewFog();
                // Transparent geometry and visual effects come next: the reactive mask of temporal AA starts here
                TemporalAA::OnFogDrawn();
            }
        }
        else if (bInsteadDrawPrimitivePostFX)
        {
            bInsteadDrawPrimitivePostFX = false;
            if (!bDeviceLost)
            {
                Init();
                NewPostFX();
                // What the scene phase draws after the post processing is not resolved, it must not be jittered
                TemporalAA::OnPostFXDrawn();
            }
        }
        else if (bInsteadDrawPrimitiveDownsample)
        {
            bInsteadDrawPrimitiveDownsample = false;
            ResolveScene();
            hbDrawPrimitivePostFX.fun();
        }
        else
        {
            hbDrawPrimitivePostFX.fun();
        }
    }

    // Whether the bound target is the water's reflection (WATER_REFLECTION_COLOUR) or a mirror's
    // (MIRROR_RT, a car's mirror outdoors, carmirrors.ixx). Their sky is drawn through the sky's main
    // branch, not the reflection map's (REFLECTION_MAP_COLOUR, the paraboloids the surfaces' sky
    // reflection comes from, phases with flag 0x40000).
    static bool IsReflectionTarget(IDirect3DDevice9* pDevice)
    {
        if (!pDevice)
            return false;
        IDirect3DSurface9* bound = nullptr;
        pDevice->GetRenderTarget(0, &bound);
        bool same = false;
        for (const char* name : { "WATER_REFLECTION_COLOUR", "MIRROR_RT" })
        {
            auto rt = rage::grcTextureFactoryPC::GetRTByName(name);
            if (same || !rt || !rt->mD3DTexture)
                continue;
            IDirect3DSurface9* surface = nullptr;
            rt->mD3DTexture->GetSurfaceLevel(0, &surface);
            same = surface && surface == bound;
            SAFE_RELEASE(surface);
        }
        SAFE_RELEASE(bound);
        return same;
    }

    static inline injector::hook_back<int(__fastcall*)(int, void*, int, int, char, char, int, char)> hbDrawSkyHook;
    // The sky's main branch, which also draws the water reflection's and a car mirror's sky: the volumetric clouds go in
    // right after it there, as into the reflection map (DrawSkyReflection).
    static int __fastcall DrawSky(int _this, void* edx, int a2, int a3, char a4, char a5, int a6, char a7)
    {
        auto pDevice = rage::grcDevice::GetD3DDevice();
        if (!bDeviceLost)
            PbrSkyBeforeDraw(pDevice);
        SkyTrace::Begin();
        const int result = DrawSkyMain(_this, edx, a2, a3, a4, a5, a6, a7);
        SkyTrace::End();
        PbrSkyAfterDraw(pDevice);
        if (pDevice && !bDeviceLost && IsReflectionTarget(pDevice))
        {
            ++PostFxResources.nCloudWaterReflectionCalls;
            RenderVolumetricClouds(pDevice, nullptr, true, kProfCloudReflectionWater);
        }
        return result;
    }

    // The scene's sky also writes the clouds' mask for the sun shafts (gta_atmoscatt_clouds, oC1) into
    // _DEFERRED_GBUFFER_0_, bound as the second target. The scene is 64 bits a pixel, the G-buffer 32:
    // a device that takes targets of different bit depths together, blending, draws the sky once, into both;
    // any other draws it twice, with the G-buffer for the mask, then without for the scene, as before.
    // The water's reflection, another size than the G-buffer, draws its sky once without it.
    static int DrawSkyMain(int _this, void* edx, int a2, int a3, char a4, char a5, int a6, char a7)
    {
        auto pDevice = rage::grcDevice::GetD3DDevice();
        if (!PostFxResources.DiffuseTex)
            return hbDrawSkyHook.fun(_this, edx, a2, a3, a4, a5, a6, a7);

        static const bool independentBitDepths = [&]()
        {
            D3DCAPS9 caps = {};
            // and blends with both bound, as the sky's layers may
            constexpr DWORD needed = D3DPMISCCAPS_MRTINDEPENDENTBITDEPTHS | D3DPMISCCAPS_MRTPOSTPIXELSHADERBLENDING;
            return SUCCEEDED(pDevice->GetDeviceCaps(&caps)) && (caps.PrimitiveMiscCaps & needed) == needed;
        }();

        IDirect3DSurface9* DiffuseSurf = nullptr;
        IDirect3DSurface9* target = nullptr;
        PostFxResources.DiffuseTex->GetSurfaceLevel(0, &DiffuseSurf);
        pDevice->GetRenderTarget(0, &target);
        D3DSURFACE_DESC diffuseDesc = {}, targetDesc = {};
        const bool scene = DiffuseSurf && target && SUCCEEDED(DiffuseSurf->GetDesc(&diffuseDesc)) && SUCCEEDED(target->GetDesc(&targetDesc)) &&
                           diffuseDesc.Width == targetDesc.Width && diffuseDesc.Height == targetDesc.Height;
        SAFE_RELEASE(target);
        if (!scene)
        {
            SAFE_RELEASE(DiffuseSurf);
            return hbDrawSkyHook.fun(_this, edx, a2, a3, a4, a5, a6, a7);
        }

        IDirect3DPixelShader9* pShader = nullptr;
        pDevice->GetPixelShader(&pShader);
        IDirect3DSurface9* oldRenderTarget1 = nullptr;
        pDevice->GetRenderTarget(1, &oldRenderTarget1);
        pDevice->SetRenderTarget(1, DiffuseSurf);
        int hr = hbDrawSkyHook.fun(_this, edx, a2, a3, a4, a5, a6, a7);
        pDevice->SetRenderTarget(1, oldRenderTarget1);
        if (!independentBitDepths)
        {
            pDevice->SetPixelShader(pShader);
            hr = hbDrawSkyHook.fun(_this, edx, a2, a3, a4, a5, a6, a7);
        }
        SAFE_RELEASE(oldRenderTarget1);
        SAFE_RELEASE(DiffuseSurf);
        SAFE_RELEASE(pShader);
        return hr;
    }

    // The sky draws the dome a second time with the moon's technique (gta_atmoscatt_clouds PS7/PS9, the clouds as well
    // as the moon) inside a scissor rectangle around the moon: CE 0x618310 projects the moon's corners with the
    // viewport's matrix at +0x200, divides by w, clamps the rectangle to the screen and draws if it is not empty. It
    // never asks whether the moon is in front: with the moon behind the camera w is negative, the corners land mirrored
    // on the screen, and the clouds the camera looks at were drawn again, in daylight too, so turning the camera
    // through the direction opposite the moon (and the moon's own) changed the clouds at once. The moon's centre
    // (sky + 0x90, as CE 0x6164a0 hands it to the projection) behind the camera now draws no moon pass. Before one is
    // drawn, the moon technique's samplers for the clouds' noise (s3 and s4, s4 and s5 with the stars) wrap as the
    // plain sky's do: the lighting phase leaves s3 clamped (BindLightingInputs), SMAA s4, and a clamped noise
    // stretched the clouds into streaks inside the rectangle.
    //
    // In front is not enough either: with the moon some 80 degrees and more off the view's axis w is a little over zero,
    // the corners land far off the screen on both sides, the clamped rectangle is the whole screen and the moon pass
    // redrew all of the sky (SkyTrace: every pass drawn had w under 0.17 and a full screen scissor, the moon itself
    // nowhere in view). The moon's quad (MoonXVector 8 long: a half-size of 0.5 / 0.9 / 8, some 0.1 out to a corner) is
    // taken 0.2 out from its centre each way. The viewport's matrix at +0x200 takes a point straight to pixels, not to
    // -1..1: tested against -1..1, only a box over the top left pixel counted as on the screen, and the moon showed in
    // the top left of the view alone, gone with a turn of a degree or two (MoonLog, 2026-10-28). w is about the cosine
    // of the angle off the view's axis (the centre is a unit vector): a corner under 0.2 of it, some 78 degrees and more
    // off the axis, where the corners blow up across the screen, or all four outside the viewport, draws no moon pass.
    // box: the four corners' extent in pixels (min x, max x, min y, max y) and whether one was that far off, for MoonLog.
    static bool MoonOnScreen(const float* centre, const float* m, const D3DVIEWPORT9& viewport, float* box = nullptr, bool* behind = nullptr)
    {
        constexpr float kRadius = 0.2f;
        constexpr float kMinW = 0.2f;
        const float len = std::sqrt(centre[0] * centre[0] + centre[1] * centre[1] + centre[2] * centre[2]);
        if (!(len > 0.0f))
            return false;
        const float c[3] = { centre[0] / len, centre[1] / len, centre[2] / len };
        const bool upright = std::fabs(c[2]) < 0.9f;
        const float a[3] = { upright ? 0.0f : 1.0f, 0.0f, upright ? 1.0f : 0.0f };
        float u[3] = { c[1] * a[2] - c[2] * a[1], c[2] * a[0] - c[0] * a[2], c[0] * a[1] - c[1] * a[0] };
        const float ul = std::sqrt(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]);
        for (float& x : u)
            x /= ul;
        const float v[3] = { c[1] * u[2] - c[2] * u[1], c[2] * u[0] - c[0] * u[2], c[0] * u[1] - c[1] * u[0] };
        float minX = 1e30f, minY = 1e30f, maxX = -1e30f, maxY = -1e30f;
        for (int corner = 0; corner < 4; ++corner)
        {
            const float su = (corner & 1) ? kRadius : -kRadius, sv = (corner & 2) ? kRadius : -kRadius;
            float p[3];
            for (int i = 0; i < 3; ++i)
                p[i] = centre[i] + (su * u[i] + sv * v[i]) * len;
            const float w = p[0] * m[3] + p[1] * m[7] + p[2] * m[11] + m[15];
            if (!(w > kMinW * len))
            {
                if (behind)
                    *behind = true;
                return false;
            }
            const float x = (p[0] * m[0] + p[1] * m[4] + p[2] * m[8] + m[12]) / w;
            const float y = (p[0] * m[1] + p[1] * m[5] + p[2] * m[9] + m[13]) / w;
            minX = (std::min)(minX, x);
            maxX = (std::max)(maxX, x);
            minY = (std::min)(minY, y);
            maxY = (std::max)(maxY, y);
        }
        if (box)
        {
            box[0] = minX;
            box[1] = maxX;
            box[2] = minY;
            box[3] = maxY;
        }
        const float left = float(viewport.X), top = float(viewport.Y);
        return maxX >= left && minX <= left + float(viewport.Width) && maxY >= top && minY <= top + float(viewport.Height);
    }

    // [DEBUG] MoonLog: each change of the moon pass's decision to GTAIV.EFLC.FusionFix.Moon.log, with what it was taken from.
    static void LogMoonDecision(const float* centre, const float* m, float w, bool onScreen, bool behind, const float* box, const D3DVIEWPORT9& screen, bool asked, bool drawn)
    {
        static int last = -1;
        const int key = int(w > 0.0f) | int(onScreen) << 1 | int(behind) << 2 | int(asked) << 3 | int(drawn) << 4;
        if (key == last)
            return;
        last = key;
        RECT scissor{};
        if (auto device = RageDirect3DDevice9::GetRuntimeDevice(); device && drawn)
            device->GetScissorRect(&scissor);
        FusionLog::Write("Moon", "Decision", "w %g onScreen %d cornerFarOff %d box x %g..%g y %g..%g viewport %lu x %lu test %d asked %d drawn %d scissor (%ld %ld %ld %ld) "
                         "centre (%g %g %g) m (%g %g %g %g | %g %g %g %g | %g %g %g %g | %g %g %g %g)\n",
                         w, int(onScreen), int(behind), box[0], box[1], box[2], box[3], screen.Width, screen.Height, int(PostFxResources.bMoonOnScreenTest), int(asked), int(drawn),
                         scissor.left, scissor.top, scissor.right, scissor.bottom, centre[0], centre[1], centre[2],
                         m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11], m[12], m[13], m[14], m[15]);
    }

    static inline injector::hook_back<bool(__fastcall*)(void*, void*, rage::grcViewport*)> hbSkyMoonScissor;
    static bool __fastcall SkyMoonScissor(void* sky, void* edx, rage::grcViewport* viewport)
    {
        if (!SkyTrace::bMoonPass)
            return false;
        if (sky && viewport)
        {
            const float* centre = reinterpret_cast<const float*>(reinterpret_cast<const uint8_t*>(sky) + 0x90);
            const float* m = &viewport->mMatrix_200[0][0];
            const float w = centre[0] * m[3] + centre[1] * m[7] + centre[2] * m[11] + m[15];
            float box[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
            bool behind = false;
            // Without the device's viewport, a screen large enough that only the far-off corners stop the pass.
            D3DVIEWPORT9 screen = { 0, 0, 16384, 16384, 0.0f, 1.0f };
            if (auto device = RageDirect3DDevice9::GetRuntimeDevice())
                device->GetViewport(&screen);
            const bool onScreen = w > 0.0f && MoonOnScreen(centre, m, screen, box, &behind);
            // [DEBUG] MoonOnScreenTest 0: only the centre behind the camera stops the moon pass, to tell whether the
            // corner test is what hides the moon.
            if (!(w > 0.0f) || (PostFxResources.bMoonOnScreenTest && !onScreen))
            {
                SkyTrace::Moon(centre, w, w > 0.0f, false);
                if (PostFxResources.bMoonLog)
                    LogMoonDecision(centre, m, w, onScreen, behind, box, screen, false, false);
                return false;
            }
            const bool drawn = hbSkyMoonScissor.fun(sky, edx, viewport);
            SkyTrace::Moon(centre, w, true, drawn);
            if (PostFxResources.bMoonLog)
                LogMoonDecision(centre, m, w, onScreen, behind, box, screen, true, drawn);
            if (!drawn)
                return false;
        }
        else if (!hbSkyMoonScissor.fun(sky, edx, viewport))
            return false;
        if (auto pDevice = rage::grcDevice::GetD3DDevice(); pDevice && !bDeviceLost)
        {
            for (DWORD i = 2; i <= 5; ++i)
            {
                pDevice->SetSamplerState(i, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP);
                pDevice->SetSamplerState(i, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);
            }
        }
        return true;
    }

    // The reflection map's sky (CE 0xdbc2ab, the sky draw's branch for render phases with flag
    // 0x40000): the volumetric clouds go in right after it, through the reflection's viewport.
    static inline injector::hook_back<int(__fastcall*)(int, void*, int, int, char, char, int, char)> hbDrawSkyReflection;
    static int __fastcall DrawSkyReflection(int _this, void* edx, int a2, int a3, char a4, char a5, int a6, char a7)
    {
        auto pSkyDevice = rage::grcDevice::GetD3DDevice();
        if (!bDeviceLost)
            PbrSkyBeforeDraw(pSkyDevice);
        const int result = hbDrawSkyReflection.fun(_this, edx, a2, a3, a4, a5, a6, a7);
        PbrSkyAfterDraw(pSkyDevice);
        ++PostFxResources.nCloudReflectionCalls;
        if (auto pDevice = rage::grcDevice::GetD3DDevice(); pDevice && !bDeviceLost)
            RenderVolumetricClouds(pDevice, nullptr, true);
        return result;
    }

    static inline SafetyHookInline RenderPedAndVehicleFakeShadowsInlineHook;
    static DWORD __cdecl RenderPedAndVehicleFakeShadows(DWORD a1)
    {
        DWORD result = RenderPedAndVehicleFakeShadowsInlineHook.unsafe_ccall<DWORD>(a1);
        if (bDeviceLost)
            return result;
        RefreshGBufferTargets();
        TraceLightingInputs(rage::grcDevice::GetD3DDevice());

        auto pDevice = rage::grcDevice::GetD3DDevice();
        if (auto vp = rage::GetCurrentViewport())
        {
            const D3DMATRIX& proj = *(const D3DMATRIX*)vp->mProjectionMatrix;
            const float camera[4] = { fabsf(proj._11), fabsf(proj._22), vp->mNearClip, vp->mFarClip };
            memcpy(PostFxResources.SkinCamera, camera, sizeof(camera));
        }
        if (auto vp = rage::GetCurrentViewport())
            SSRTrace::Line("lighting phase: vp %p %dx%d", static_cast<void*>(vp), int(vp->mWidth), int(vp->mHeight));
        ProfilerMark(pDevice, kProfAO, true);
        RenderAmbientOcclusion();
        ProfilerMark(pDevice, kProfAO, false);
        ProfilerMark(pDevice, kProfSSR, true);
        RenderScreenSpaceReflections();
        ProfilerMark(pDevice, kProfSSR, false);
        ProfilerMark(pDevice, kProfContact, true);
        RenderContactShadows();
        ProfilerMark(pDevice, kProfContact, false);
        ProfilerMark(pDevice, kProfGI, true);
        RenderIndirectLight();
        ProfilerMark(pDevice, kProfGI, false);
        // FusedLightingPasses: contact shadows the indirect light's passes did not take
        ProfilerMark(pDevice, kProfContact, true);
        FinishContactShadows();
        ProfilerMark(pDevice, kProfContact, false);
        // deferred_lighting draws after this; BindSSRTexture bound last frame's results.
        if (pDevice)
        {
            BindLightingInputs(pDevice);
            SetLightingStage(pDevice, 1);
        }

        return result;
    }

    // The game's light shaft loop (CE 0xAC2A09) draws a shaft with the shadowed shaft technique
    // when a shadow map is found for its light. Headlights nearly always have one there, and a
    // shaft drawn with it shows nothing, so unless VolumetricLightHeadlightShadow is on, the draw
    // hook clears that choice for lights with the headlight flag and they take the plain one.
    static inline SafetyHookMid shShaftDraw{};
    // A headlight's cone is round and aimed level, so the upper half of its shaft rose metres
    // above the road. Before the loop draws a shaft (CE 0xAC4580) it copies the light's direction
    // and tangent to its stack; for headlights the aim hook turns those copies down by
    // VolumetricLightHeadlightPitch, about the level axis across the beam. The light itself, which
    // lights the road and casts the headlight's shadow, keeps its aim.
    static inline SafetyHookMid shShaftAim{};

    // Traffic lights and fires (0x200) get no shadow map, so their contact shadow stood alone: at
    // night, in the shadow of a street light, the light of a traffic light coloured the ground
    // right up to a car, and its contact shadow cut a black band along the car into that colour.
    // At the top of the loop that draws each of the frame's lights (CE 0xAC10B7, edi the light
    // + 0x28, its flags at edi + 0x20), contact shadows go off for those lights and back on after.
    static inline SafetyHookMid shLocalContactLight{};

    // DepthBoundsLights: each light of the main view drawn only where the scene's depth lies within its sphere, by the
    // depth bounds test (the 'NVDB' render states, which DXVK takes): the pixels of its circle on the screen with a wall
    // far behind it or something right in front of the camera are left before its shader runs. The game does this
    // itself (CE 0xac2fc0, 0x420f90), but with the plain projected depth, and FusionFix stores the logarithmic depth
    // the shaders write (log2(z / near) / log2(far / near), c209): its calls are left out (shaders.ixx) and the bounds
    // are worked out here in that depth.
    static inline int nDepthBoundsSupport = -1;     // -1 not asked yet, else whether the device takes 'NVDB'
    static inline bool bDepthBoundsOn = false;

    static void SetRenderStateBoth(IDirect3DDevice9* device, D3DRENDERSTATETYPE state, DWORD value)
    {
        device->SetRenderState(state, value);
        if (auto real = RealDevice(device); real != device)
            real->SetRenderState(state, value);
    }

    static void DepthBoundsOff(IDirect3DDevice9* pDevice)
    {
        if (!bDepthBoundsOn || !pDevice)
            return;
        SetRenderStateBoth(pDevice, D3DRS_ADAPTIVETESS_X, 0);
        bDepthBoundsOn = false;
    }

    static bool DepthBoundsSupported(IDirect3DDevice9* pDevice)
    {
        if (nDepthBoundsSupport < 0)
        {
            nDepthBoundsSupport = 0;
            IDirect3D9* d3d = nullptr;
            if (SUCCEEDED(RealDevice(pDevice)->GetDirect3D(&d3d)) && d3d)
            {
                nDepthBoundsSupport = SUCCEEDED(d3d->CheckDeviceFormat(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, 0,
                    D3DRTYPE_SURFACE, static_cast<D3DFORMAT>(MAKEFOURCC('N', 'V', 'D', 'B')))) ? 1 : 0;
                d3d->Release();
            }
            FusionLog::Write("PostFx", "DepthBounds", "the device %s the depth bounds test ('NVDB')", nDepthBoundsSupport ? "takes" : "does not take");
        }
        return nDepthBoundsSupport > 0;
    }

    static void SetLightDepthBounds(IDirect3DDevice9* pDevice, const rage::CLightSource& light)
    {
        auto& R = PostFxResources;
        auto* vp = rage::GetCurrentViewport();
        const bool sphere = light.mType == rage::LT_POINT || light.mType == rage::LT_SPOT || light.mType == rage::LT_CLAMPED;
        if (!R.bDepthBoundsLights || !vp || !sphere || !(light.mRadius > 0.0f) || !(vp->mNearClip > 0.0f) ||
            !(vp->mFarClip > vp->mNearClip) || !DepthBoundsSupported(pDevice))
        {
            DepthBoundsOff(pDevice);
            return;
        }
        // The light's distance along the view: the camera looks down the view inverse's -z
        const float (&inv)[4][4] = vp->mViewInverseMatrix;
        const float dx = light.mPosition.x - inv[3][0], dy = light.mPosition.y - inv[3][1], dz = light.mPosition.z - inv[3][2];
        const float along = -(dx * inv[2][0] + dy * inv[2][1] + dz * inv[2][2]);
        // A little more than its radius: the depth is stored in 24 bits
        const float reach = light.mRadius * 1.02f + 0.1f;
        const float nearClip = vp->mNearClip, farClip = vp->mFarClip;
        const float scale = 1.0f / std::log2(farClip / nearClip);
        auto depth = [&](float z) { return std::clamp(std::log2((std::max)(z, nearClip) / nearClip) * scale, 0.0f, 1.0f); };
        const float lo = depth(along - reach), hi = depth(along + reach);
        SetRenderStateBoth(pDevice, D3DRS_ADAPTIVETESS_Z, std::bit_cast<DWORD>(lo));
        SetRenderStateBoth(pDevice, D3DRS_ADAPTIVETESS_W, std::bit_cast<DWORD>(hi));
        if (!bDepthBoundsOn)
        {
            SetRenderStateBoth(pDevice, D3DRS_ADAPTIVETESS_X, MAKEFOURCC('N', 'V', 'D', 'B'));
            bDepthBoundsOn = true;
        }
    }

    // c206 for the light about to be drawn: a headlight's (a spot light of 8 m or more with the
    // vehicle flag, as InstallShaftHooks tells them) the car's level right and half its lamps'
    // spacing, from which the shaders take its highlight as one from each lamp; other lights none.
    // Only the beam of both lamps is split: the game draws a car's two lamps as one light between
    // them with the "headlights" projected texture (CE 0xA3E070), and a lamp left alone by a broken
    // one as a light of its own at that lamp with none (0xA3DE90), whose highlight stays one.
    static bool IsTwinHeadlight(const rage::CLightSource& light)
    {
        return light.mProjTexHash != 0;
    }

    static void SetLightGGXShape(const rage::CLightSource& light)
    {
        auto& R = PostFxResources;
        float shape[4] = {};
        if (R.GGXLightingEnabled() && R.fLightsGGX > 0.0f && R.fLightsGGXHeadlights > 0.0f && light.mType == rage::LT_SPOT &&
            (light.mFlags & rage::LF_VEHICLE) && light.mRadius >= 8.0f)
        {
            // dir x up, level
            const float kx = light.mDirection.y, ky = -light.mDirection.x;
            const float len = std::sqrt(kx * kx + ky * ky);
            if (len > 1e-3f)
            {
                shape[0] = kx / len;
                shape[1] = ky / len;
                shape[3] = IsTwinHeadlight(light) ? R.fLightsGGXHeadlights : 0.0f;
                ++R.nLightGGXHeadlights;
            }
        }
        ++R.nLightGGXLights;
        if (std::memcmp(shape, R.LightGGXShape, sizeof(shape)) == 0)
            return;
        auto pDevice = rage::grcDevice::GetD3DDevice();
        if (!pDevice)
            return;
        std::memcpy(R.LightGGXShape, shape, sizeof(shape));
        pDevice->SetPixelShaderConstantF(206, shape, 1);
    }

    // A headlight the light loop is about to draw, as SetLightGGXShape tells them, kept for its glints.
    static void CollectGlintLight(const rage::CLightSource& light)
    {
        auto& R = PostFxResources;
        if (R.nGlintCandidates >= R.kGlintCandidates || light.mType != rage::LT_SPOT || !(light.mFlags & rage::LF_VEHICLE) ||
            light.mRadius < 8.0f || light.mIntensity <= 0.0f)
            return;
        auto& g = R.GlintCandidates[R.nGlintCandidates++];
        g.position[0] = light.mPosition.x;
        g.position[1] = light.mPosition.y;
        g.position[2] = light.mPosition.z;
        g.direction[0] = light.mDirection.x;
        g.direction[1] = light.mDirection.y;
        g.direction[2] = light.mDirection.z;
        g.colour[0] = light.mColor.x * light.mIntensity;
        g.colour[1] = light.mColor.y * light.mIntensity;
        g.colour[2] = light.mColor.z * light.mIntensity;
        g.radius = light.mRadius;
        g.distance = 0.0f;
        g.twin = IsTwinHeadlight(light);
        // What the game gives headlights, for the log: the ranges of intensity and outer cone.
        if (R.nGlintCandidates == 1)
        {
            R.GlintsLastIntensity[0] = R.GlintsLastIntensity[1] = light.mIntensity;
            R.GlintsLastCone[0] = R.GlintsLastCone[1] = light.mOuterConeAngle;
        }
        R.GlintsLastIntensity[0] = (std::min)(R.GlintsLastIntensity[0], light.mIntensity);
        R.GlintsLastIntensity[1] = (std::max)(R.GlintsLastIntensity[1], light.mIntensity);
        R.GlintsLastCone[0] = (std::min)(R.GlintsLastCone[0], light.mOuterConeAngle);
        R.GlintsLastCone[1] = (std::max)(R.GlintsLastCone[1], light.mOuterConeAngle);
    }

    // Whether the game has a shadow map for this light this frame, read as its own lookup does (CE 0x925db0, which
    // deferred lighting calls for each light; called again here it would clear a cache entry's flag): off unless
    // [0x1036780]; buffer [0x1174794]; a cached map where (buffer * 16 + cache index) * 0x100 + 0x119d1d0 is set;
    // a dynamic one in the 7 keys at 0x119fc08 + buffer * 0x880, 0x110 apart. Without the layout, by the flags alone
    static inline uintptr_t ShadowLookupBase = 0;
    // Only a dynamic slot counts: a cached map holds the static world only.
    static bool HasShadowMap(const rage::CLightSource& light)
    {
        if (!(light.mFlags & (rage::LF_STATIC_SHADOW | rage::LF_DYNAMIC_SHADOW)))
            return false;
        if (!ShadowLookupBase)
            return true;
        const auto at = [](uintptr_t address) { return ShadowLookupBase + address - 0x400000; };
        if (!*reinterpret_cast<const uint8_t*>(at(0x1036780)))
            return false;
        const int buffer = *reinterpret_cast<const int*>(at(0x1174794));
        if (buffer < 0 || buffer > 1)
            return true;
        // A lamp of a pair on one post uses the other's map (PairedLampDistance)
        uint32_t keys[2] = { uint32_t(light.mCastShadows), VehicleBoxShadowsBridge::SharedMapKey ? VehicleBoxShadowsBridge::SharedMapKey(uint32_t(light.mCastShadows)) : 0u };
        if (light.mFlags & rage::LF_DYNAMIC_SHADOW)
            for (int i = 0; i < 7; i++)
                for (const auto key : keys)
                    if (key && *reinterpret_cast<const uint32_t*>(at(0x119FC08) + buffer * 0x880 + i * 0x110) == key)
                        return true;
        return false;
    }

    static void InstallLocalContactLightHook()
    {
        auto pattern = hook::pattern("83 C7 28 89 7C 24 1C 8B 47 1C 85 C0");
        if (pattern.empty())
            return;
        if (auto base = GameBase(); shadow_lookup_layout::Validate(base))
            ShadowLookupBase = base;
        shLocalContactLight = safetyhook::create_mid(pattern.get_first(7), [](SafetyHookContext& regs)
        {
            auto& R = PostFxResources;
            if (!R.bLocalContactPass)
                return;
            if (nLightingStage == 1)
            {
                SetLightingStage(rage::grcDevice::GetD3DDevice(), 2);
                // Keep the native light list, including short-lived flashes. Only suppress
                // its volume draws when both ends of this loop are hooked and DXR is ready.
                if (shShaftLoopStart && Upscaler::ObserveRayTracingLight && R.SkipReflectionCaptures())
                {
                    skippedLampFrame = FrameHistory::Frame();
                    RenderSkip::pSkipLightVolume = []() -> bool
                    {
                        return nLightingStage == 2 && skippedLampFrame == FrameHistory::Frame();
                    };
                }
            }
            const auto& light = *reinterpret_cast<const rage::CLightSource*>(regs.edi - 0x28);
            if (RenderSkip::pSkipLightVolume && RenderSkip::pSkipLightVolume() && Upscaler::ObserveRayTracingLight)
            {
                Upscaler::ObserveRayTracingLight(light, R.fLightsGGXHeadlights);
                return;
            }
            SetLightDepthBounds(rage::grcDevice::GetD3DDevice(), light);
            // LightEarlyOut: b5 lets the light shaders leave the shadow map's filter and the GGX lobes out outside the
            // light's sphere (zz_sphere_early_out.patch); no game shader reads b5
            if (auto device = rage::grcDevice::GetD3DDevice())
            {
                const BOOL earlyOut = R.bLightEarlyOut ? TRUE : FALSE;
                device->SetPixelShaderConstantB(5, &earlyOut, 1);
                // LightVolumeDepth: vs b5 has the light volume's vertex shader give the log depth, which the light shaders
                // no longer write (zz_volume_depth.patch), so the depth test runs before them; off, every pixel passes
                const BOOL volumeDepth = R.bLightVolumeDepth ? TRUE : FALSE;
                device->SetVertexShaderConstantB(5, &volumeDepth, 1);
                // LocalContactShadowsFillerPlayer 0: b6 leaves the player out of the contact shadows of the filler
                // lights inside a room (PS11 alone reads it, zz_z_zz_filler_body_shadows.patch); no game shader reads b6
                const BOOL skipPlayer = R.bLocalContactShadowsFillerPlayer ? FALSE : TRUE;
                device->SetPixelShaderConstantB(6, &skipPlayer, 1);
                if (auto real = RealDevice(device); real != device)
                {
                    real->SetPixelShaderConstantB(5, &earlyOut, 1);
                    real->SetVertexShaderConstantB(5, &volumeDepth, 1);
                    real->SetPixelShaderConstantB(6, &skipPlayer, 1);
                }
            }
            SetLightGGXShape(light);
            CollectGlintLight(light);
            const bool dxrContact = Upscaler::ObserveRayTracingLight &&
                Upscaler::ObserveRayTracingLight(light, R.fLightsGGXHeadlights);
            auto pDevice = rage::grcDevice::GetD3DDevice();
            if (!pDevice)
                return;
            // False where its map leaves the cars out for their boxes: the contact shadow then goes with the boxes.
            bool mapped = HasShadowMap(light);
            const float boxed = VehicleBoxShadows::SetForLight(pDevice, light, mapped);
            // c195: the sphere round the player's bones, which b6 has the filler lights' contact shadows pass over (only
            // PS11 reads it; the other shaders naming c195 define it themselves)
            {
                float sphere[4];
                VehicleBoxShadows::PlayerSphere(sphere);
                pDevice->SetPixelShaderConstantF(195, sphere, 1);
                if (auto real = RealDevice(pDevice); real != pDevice)
                    real->SetPixelShaderConstantF(195, sphere, 1);
            }
            if (R.LocalContactShadowConsts[7] == 0.0f)
                return;
            // A contact shadow only belongs where a shadow shows the car: the light's own map in a dynamic slot, or
            // the boxes of the cars it reaches. Elsewhere (no slot, lit from its cache, lights casting no shadows) it
            // stood alone, a dark frame around a car with no shadow, and LocalContactShadowsWithoutShadowMap applies. In a
            // room scene, lights inside only (0x20 without 0x40) that cast no shadows at all keep theirs, as most in
            // buildings do. Tunnel lamps are flagged inside too, and there the frame ran along the car from back to front
            // under every lamp it passed.
            // Not while you drive: a tunnel counts as a room scene, its lamps are lights inside that cast no shadows,
            // and their contact shadows showed only as outlines round the cars, box shadows or not.
            const bool insideOnly = R.bInteriorScene && !R.bPlayerInCar && (light.mFlags & 0x60) == 0x20 &&
                !(light.mFlags & (rage::LF_STATIC_SHADOW | rage::LF_DYNAMIC_SHADOW));
            // With boxes it comes in and goes out with them: at full at once, its frame showed round the car before
            // the box's shadow under it had faded in, and stayed after it had faded out, a blink behind the car. Only
            // VehicleBoxShadowsContact of it: its sharp edge along the car's own outline did not meet the box's softer,
            // rounder shadow.
            // A light inside that boxes a car gives it up as the boxes come in too: tunnel lamps are such lights, and
            // a tunnel counts as a room scene.
            const float unshadowed = R.VehicleBoxShadowsEnabled() ? R.fLocalContactShadowUnshadowed : 0.0f;
            const float box = (std::min)(boxed, 1.0f);
            const float fromBoxes = box * R.fVehicleBoxShadowContact;
            const float intensity = dxrContact || (light.mFlags & 0x200) ? 0.0f
                : unshadowed >= 1.0f || mapped
                    ? R.fLocalContactShadowIntensity
                    : insideOnly
                        ? R.fLocalContactShadowIntensity * (1.0f - box * (1.0f - R.fVehicleBoxShadowContact))
                        : R.fLocalContactShadowIntensity * (unshadowed + (1.0f - unshadowed) * fromBoxes);
            const bool off = intensity <= 0.0f;
            if (!off && intensity != R.fLocalContactLightIntensity)
            {
                float consts[4] = { R.LocalContactShadowConsts[0], R.LocalContactShadowConsts[1], R.LocalContactShadowConsts[2], intensity };
                pDevice->SetPixelShaderConstantF(202, consts, 1);
                R.fLocalContactLightIntensity = intensity;
            }
            if (off == R.bLocalContactLightOff)
                return;
            R.bLocalContactLightOff = off;
            const float none[4] = {};
            pDevice->SetPixelShaderConstantF(203, off ? none : &R.LocalContactShadowConsts[4], 1);
        });
    }

    // The start of the game's light shaft loop (CE 0xac29cd, the shaft count read), for the profiler.
    static inline SafetyHookMid shShaftLoopStart{};

    static void InstallShaftLoopProfiler()
    {
        auto pattern = hook::pattern("8B 35 ? ? ? ? 89 74 24 38 E8 ? ? ? ? 50 E8 ? ? ? ? 83 C4 08 80 7D 08 00 74 0E FF 35 ? ? ? ? E8 ? ? ? ? 83 C4 04 85 F6 0F 8E");
        if (pattern.empty())
            return;
        shShaftLoopStart = safetyhook::create_mid(pattern.get_first(0), [](SafetyHookContext&)
        {
            auto pDevice = rage::grcDevice::GetD3DDevice();
            DepthBoundsOff(pDevice);
            if (nLightingStage > 0)
                SetLightingStage(pDevice, 3);
            // Every light of the main view is drawn by now, and its target is still the lit scene.
            auto& R = PostFxResources;
            if (R.bLocalContactPass && !R.bGlintsDone)
            {
                R.bGlintsDone = true;
                RenderHeadlightGlints(pDevice);
            }
        });
    }

    static void InstallShaftHooks()
    {
        auto& R = PostFxResources;
        if (!R.nVolumetricLightHeadlightFlag)
            return;
        if (!R.bVolumetricLightHeadlightShadow)
        {
            auto pattern = hook::pattern("A1 ? ? ? ? 0F 28 05 ? ? ? ? 0F 29 84 24 A0 00 00 00 F3 0F 10 44 06 70");
            if (!pattern.empty())
            {
                static uintptr_t* list = *pattern.get_first<uintptr_t*>(1);
                shShaftDraw = safetyhook::create_mid(pattern.get_first(0), [](SafetyHookContext& regs)
                {
                    const auto& light = *reinterpret_cast<const rage::CLightSource*>(*list + regs.esi);
                    if (PostFxResources.VolumetricLight() && (light.mFlags & PostFxResources.nVolumetricLightHeadlightFlag))
                        *reinterpret_cast<uint8_t*>(regs.esp + 0xF) = 0;
                });
            }
        }
        if (R.fVolumetricLightHeadlightPitch != 0.0f)
        {
            // The copies of direction (esp + 0xF0) and tangent (esp + 0xE0), then push 0; the
            // hook sits on the load of the outer cone angle right after, eax the light list and
            // esi this light's offset in it.
            auto pattern = hook::pattern("F3 0F 10 04 06 F3 0F 11 84 24 F0 00 00 00 F3 0F 10 44 06 04 F3 0F 11 84 24 F4 00 00 00 "
                                         "F3 0F 10 44 06 08 F3 0F 11 84 24 F8 00 00 00 F3 0F 10 44 06 10 F3 0F 11 84 24 E0 00 00 00 "
                                         "F3 0F 10 44 06 14 F3 0F 11 84 24 E4 00 00 00 F3 0F 10 44 06 18 6A 00 "
                                         "F3 0F 11 84 24 EC 00 00 00 F3 0F 10 6C 06 5C");
            if (!pattern.empty())
            {
                static const float pitch = R.fVolumetricLightHeadlightPitch * 3.14159265f / 180.0f;
                static const float c = std::cos(pitch), s = -std::sin(pitch);
                shShaftAim = safetyhook::create_mid(pattern.get_first(0x5B), [](SafetyHookContext& regs)
                {
                    const auto& light = *reinterpret_cast<const rage::CLightSource*>(regs.eax + regs.esi);
                    if (!PostFxResources.VolumetricLight() || !(light.mFlags & PostFxResources.nVolumetricLightHeadlightFlag))
                        return;
                    // 4 bytes further off esp for the push 0.
                    float* dir = reinterpret_cast<float*>(regs.esp + 0xF4);
                    float* tangent = reinterpret_cast<float*>(regs.esp + 0xE4);
                    // The level axis across the beam, dir x up.
                    float kx = dir[1], ky = -dir[0];
                    const float len = std::sqrt(kx * kx + ky * ky);
                    if (len < 1e-3f)
                        return; // aimed straight up or down
                    kx /= len;
                    ky /= len;
                    // Rodrigues: v cos + (k x v) sin + k (k . v)(1 - cos), turning down.
                    auto turn = [&](float* v)
                    {
                        const float kv = kx * v[0] + ky * v[1];
                        const float cx = ky * v[2], cy = -kx * v[2], cz = kx * v[1] - ky * v[0];
                        v[0] = v[0] * c + cx * s + kx * kv * (1.0f - c);
                        v[1] = v[1] * c + cy * s + ky * kv * (1.0f - c);
                        v[2] = v[2] * c + cz * s;
                    };
                    turn(dir);
                    turn(tangent);
                });
            }
        }
    }

    // Most people's heads and every player's hands are drawn with gta_ped, the shader of clothes,
    // which cannot tell skin in a pixel; the component loops of the ped draw can. Each turn of
    // the loop (CE 0xAB7C20 for component peds, 0xAB7EB0 the other) sets c150.x for its
    // component: a quarter step for HEAD and HAND, which gta_ped and gta_ped_reflect add to the
    // material ID as the skin shaders do (ped_skin_scattering_mask.patch), 0 for the rest. FACE,
    // the last turn, leaves it at 0 for whatever is drawn next.
    static inline SafetyHookMid shPedSkinComponent[2]{};

    static void MarkPedSkin(uintptr_t component)
    {
        auto& R = PostFxResources;
        const bool on = R.SkinScatteringEnabled() || R.SSRDebugMode() == R.kSkinDebugMode;
        const float mark[4] = { (on && (component == 0 || component == 4)) ? 0.25f / 255.0f : 0.0f, 0.0f, 0.0f, 0.0f };
        if (auto pDevice = rage::grcDevice::GetD3DDevice())
            pDevice->SetPixelShaderConstantF(150, mark, 1);
    }

    static void InstallPedSkinHooks()
    {
        auto pattern = hook::pattern("8B 44 24 24 8B B6 28 01 00 00 0F B6 7C 28 5C 0F B7 46 0C");
        if (!pattern.empty())
            shPedSkinComponent[0] = safetyhook::create_mid(pattern.get_first(0), [](SafetyHookContext& regs) { MarkPedSkin(regs.ebp); });
        pattern = hook::pattern("80 78 5C 00 74 09 83 FE 03 0F 84 ? ? ? ? 80 BE ? ? ? ? 00 0F 84");
        if (!pattern.empty())
            shPedSkinComponent[1] = safetyhook::create_mid(pattern.get_first(0), [](SafetyHookContext& regs) { MarkPedSkin(regs.esi); });
    }

    // Runs as the game copies each light into the frame's draw list, on the main thread.
    static void OnAfterCopyLight(rage::CLightSource* light)
    {
        auto& R = PostFxResources;
        if (!light)
            return;
        // Building Fill Lights off: the large exterior map lights, no interior, vehicle, traffic
        // light or fire, that flood whole squares go dark.
        constexpr uint32_t fillMask = rage::LF_MAP | rage::LF_INTERIOR | rage::LF_EXTERIOR | rage::LF_VEHICLE | rage::LF_TRAFFIC;
        if (!R.bFillLights && (light->mFlags & fillMask) == (rage::LF_MAP | rage::LF_EXTERIOR) &&
            (light->mType == rage::LT_POINT || light->mType == rage::LT_SPOT) && light->mRadius >= R.fFillLightsMinRadius)
            light->mIntensity = 0.0f;
        if (!R.VolumetricLight() || R.fVolumetricLightIntensity <= 0.0f)
            return;

        float cameraPos[3]{};
        GameCamera::Position(cameraPos);
        const float dx = cameraPos[0] - light->mPosition.x;
        const float dy = cameraPos[1] - light->mPosition.y;
        const float dz = cameraPos[2] - light->mPosition.z;
        const float distance = std::sqrt(dx * dx + dy * dy + dz * dz);

        // Spot lights of 8 to 20 m, most of lamppost.img, none of a vehicle, traffic light, the
        // unculled source or a filler light, and none with a shaft already; headlights are the spot lights
        // of at least 8 m with the headlight flag (smaller ones are tail and brake lights),
        // whatever their other flags.
        if (light->mType != rage::LT_SPOT || (light->mFlags & rage::LF_SHAFT))
            return;
        const uint32_t headlightFlag = R.nVolumetricLightHeadlightFlag;
        const bool headlight = headlightFlag && (light->mFlags & headlightFlag) && light->mRadius >= 8.0f &&
                               R.fVolumetricLightHeadlightIntensity > 0.0f;
        constexpr uint32_t noShaft = rage::LF_TRAFFIC | rage::LF_VEHICLE | rage::LF_UNCULLED | rage::LF_FILLER | rage::LF_SHAFT;
        if (!headlight && (light->mRadius < 8.0f || light->mRadius > 20.0f || (light->mFlags & noShaft)))
            return;
        const float fadeStart = R.fVolumetricLightMaxDistance * 0.3f;
        const float x = std::clamp((distance - fadeStart) / (R.fVolumetricLightMaxDistance - fadeStart), 0.0f, 1.0f);
        const float fade = 1.0f - x * x * (3.0f - 2.0f * x);
        if (fade <= 0.0f)
            return;

        light->mFlags |= rage::LF_SHAFT;
        if (headlight)
            light->mFlags |= R.nVolumetricLightHeadlightAddFlags;
        light->mVolumeIntensity = (headlight ? R.fVolumetricLightHeadlightIntensity : R.fVolumetricLightIntensity) * fade;
        // The shaft mesh reaches about 0.66 to 0.85 of radius times scale (light shaft VS), so
        // headlights take a scale that gives the same length to low beams of 33 m and high
        // beams of 75 to 98 m, never past their own reach.
        light->mVolumeScale = headlight ? (std::min)(R.fVolumetricLightHeadlightLength / light->mRadius, 1.0f)
                                        : R.fVolumetricLightScale;
    }

public:
    // BindLightingInputs runs before RAGE has installed the sun shader.
    // Read the real device once the directional pass has its G-buffer bound.
    static void CaptureDirectionalLight(IDirect3DDevice9* device, D3DPRIMITIVETYPE, UINT)
    {
        if (nLightingStage != 1 || !device) return;
        auto& R = PostFxResources;
        const auto frame = FrameHistory::Frame();
        if (R.nGameLightsFrame == frame || !R.mDiffuseRT || !R.mNormalRT || !R.mSpecularRT) return;
        auto bound = [&](DWORD sampler, IDirect3DBaseTexture9* expected)
        {
            IDirect3DBaseTexture9* texture = nullptr;
            if (!expected || FAILED(device->GetTexture(sampler, &texture))) return false;
            const bool match = texture == expected;
            SAFE_RELEASE(texture);
            return match;
        };
        if (!bound(0, R.mDiffuseRT->mD3DTexture) || !bound(1, R.mNormalRT->mD3DTexture) ||
            !bound(2, R.mSpecularRT->mD3DTexture)) return;
        float direct[2][4]{}, ambient[2][4]{};
        if (FAILED(device->GetPixelShaderConstantF(17, direct[0], 2)) ||
            FAILED(device->GetPixelShaderConstantF(37, ambient[0], 2))) return;
        const auto& light = direct[0];
        const float len = std::sqrt(light[0]*light[0] + light[1]*light[1] + light[2]*light[2]);
        if (!(len > 0.9f && len < 1.1f && direct[1][3] >= 0.f && direct[1][3] < 64.f)) return;
        for (int i = 0; i < 3; ++i)
            if (!std::isfinite(direct[1][i]) || !std::isfinite(ambient[0][i]) || !std::isfinite(ambient[1][i])) return;
        for (int i = 0; i < 3; ++i)
        {
            R.GameDirLightDirection[i] = -light[i] / len;
            R.GameDirLightColor[i] = (std::max)(0.f, direct[1][i]);
            R.GameAmbient0[i] = (std::max)(0.f, ambient[0][i]);
            R.GameAmbient1[i] = std::clamp(ambient[1][i], -32.f, 32.f);
        }
        R.GameDirSpecular = light[3] >= 0.f && light[3] < 64.f ? light[3] : -1.f;
        R.GameDirLightIntensity = direct[1][3];
        R.nGameLightsFrame = frame;
    }

    // What deferred_lighting reads besides the game's own inputs: s3 the SSR result (the cleared
    // SSR target while SSR is off, else a transparent 1x1), s9 the contact shadows while they
    // are valid, s8 the indirect light, c202-c204 the local light contact shadow constants, and
    // c201, c205 and s11 (the material IDs) the light on skin.
    static void BindLightingInputs(IDirect3DDevice9* pDevice)
    {
        auto& R = PostFxResources;
        // Cloud direction is also needed before the directional draw.
        {
            float light[4] = {};
            if (SUCCEEDED(pDevice->GetPixelShaderConstantF(17, light, 1)))
            {
                const float len = std::sqrt(light[0] * light[0] + light[1] * light[1] + light[2] * light[2]);
                if (len > 0.9f && len < 1.1f)
                {
                    for (int i = 0; i < 3; ++i)
                        R.CloudLightDir[i] = -light[i] / len;
                    R.nCloudLightFrame = FrameHistory::Frame();
                }
            }
        }
        // globalScalars.w, the game's scale of its reflections (set from 0xaf3af6 each frame), for SSR on car bodies.
        {
            float scalars[4] = {};
            if (SUCCEEDED(pDevice->GetPixelShaderConstantF(39, scalars, 1)) && scalars[3] >= 0.0f && scalars[3] < 100.0f)
                R.fGameReflectionScale = scalars[3];
        }
        // s9 is read by no game shader, and the car glass takes it over right after lighting.
        if (R.bContactValid && R.ContactResult)
        {
            BindSampler(pDevice, 9, R.ContactResult, D3DTEXF_POINT);
            R.bContactBound = true;
        }
        else if (R.bContactBound)
        {
            SetTextureBoth(pDevice, 9, nullptr);
            R.bContactBound = false;
        }
        pDevice->SetPixelShaderConstantF(202, R.LocalContactShadowConsts, 3);
        R.bLocalContactPass = true;
        VehicleBoxShadows::Off(pDevice);
        R.bLocalContactLightOff = false;
        R.fLocalContactLightIntensity = R.LocalContactShadowConsts[3];

        // The sun on skin: c201 the scale of the N.L curve less 1, c205 its offset and the red penumbra.
        {
            const float k = R.SkinScatteringEnabled() ? R.fSkinLighting : 0.0f;
            const float wrap[3] = { 0.35f * k, 0.25f * k, 0.2f * k };
            float scale[4] = {}, offset[4] = {};
            for (int i = 0; i < 3; ++i)
            {
                scale[i] = 1.0f / (1.0f + wrap[i]) - 1.0f;
                offset[i] = wrap[i] / (1.0f + wrap[i]);
            }
            offset[3] = (std::min)(0.2f * k, 1.0f);
            pDevice->SetPixelShaderConstantF(201, scale, 1);
            pDevice->SetPixelShaderConstantF(205, offset, 1);
        }
        // The GGX highlights. c200: x the strength (0 the game's own), halved since the shaders
        // divide by twice the visibility's denominator, y the Fresnel rise, z the lights' radius
        // squared, w the lobe's stretch along the light, squared. c165: the fill lights' share,
        // the sun's (0 its own highlight), the environment BRDF's blend, the highlight's ceiling. c206, the headlights'
        // spacing, is set per light (InstallLocalContactLightHook); s13 the G-buffer's specular for
        // the fill lights, read by no game shader while the lights are drawn.
        {
            const bool enabled = R.GGXLightingEnabled();
            const bool on = enabled && R.fLightsGGX > 0.0f;
            const float stretch = 1.0f + R.fLightsGGXStretch;
            const float c200[4] = { on ? R.fLightsGGX * 0.5f : 0.0f, R.fLightsGGXFresnel, R.fLightsGGXSize * R.fLightsGGXSize, stretch * stretch };
            const float c165[4] = { on ? R.fLightsGGXFillLights : 0.0f, on ? R.fLightsGGXSun : 0.0f, enabled ? R.fLightsGGXEnvironment : 0.0f, R.fLightsGGXMax };
            pDevice->SetPixelShaderConstantF(200, c200, 1);
            pDevice->SetPixelShaderConstantF(165, c165, 1);
            // c183: alpha squared = w / (x n + 2), the peak times y + z alpha squared; c184: x a widening
            // added to alpha squared, y how far the stretch turns from the light to the view.
            const float soft = R.fLightsGGXSoft;
            const float c183[4] = { 4.0f - 3.0f * soft, 1.0f - soft, 32.0f * soft, 2.0f + 1.38f * soft };
            const float c184[4] = { 0.04f * soft, R.fLightsGGXStretchView, 0.0f, 0.0f };
            pDevice->SetPixelShaderConstantF(183, c183, 1);
            pDevice->SetPixelShaderConstantF(184, c184, 1);
            std::memset(R.LightGGXShape, 0, sizeof(R.LightGGXShape));
            pDevice->SetPixelShaderConstantF(206, R.LightGGXShape, 1);
            R.nGlintCandidates = 0;
            R.bGlintsDone = false;
            if (R.mSpecularRT && R.mSpecularRT->mD3DTexture)
            {
                BindSampler(pDevice, 13, R.mSpecularRT->mD3DTexture, D3DTEXF_POINT);
                R.bSpecularBound = true;
            }
        }
        // The sun on materials with no specular map (x) and the cloud shadows (yzw, c198, c199, s12).
        {
            float threshold = 0.0f, bias = 0.0f, thickness = 0.0f;
            if (R.bCloudParamsRegistered)
            {
                threshold = rage::grmShaderInfo::getShaderParamData(R.CloudThresholdIdx)[0];
                bias = rage::grmShaderInfo::getShaderParamData(R.CloudBiasIdx)[0];
                thickness = rage::grmShaderInfo::getShaderParamData(R.CloudThicknessIdx)[0];
            }
            // Until the sky has been drawn once its parameters read zero, which is no cloud at all.
            R.bCloudLastFromGame = !(threshold == 0.0f && bias == 0.0f);
            if (threshold == 0.0f && bias == 0.0f)
            {
                threshold = 1.6f;
                bias = 0.6f;
            }
            if (thickness <= 0.0f)
                thickness = 1.0f;
            float coverageShift = R.fCloudShadowsCoverage;
            float deckHeight = R.fCloudShadowsHeight;
            const double seconds = CTimer::m_snTimeInMilliseconds ? *CTimer::m_snTimeInMilliseconds * 0.001 : 0.0;
            R.UpdateCloudLayer(seconds);
            // The game's flat clouds under the volumetric ones, by VolumetricCloudsVanilla:
            // gta_atmoscatt_clouds draws them where CloudThreshold * noise - CloudBias is above
            // 0, so threshold * v and bias towards 1 by 1 - v fade them out at 0. Its high layer
            // (TopCloudBiasDetailThresholdHeight: x bias, z threshold, saturate(z * noise - x)) fades
            // the same way: it is mapped by the dome's texture coordinates, not by direction, and
            // came out drawn out in streaks at some angles under the volumetric clouds.
            if (R.bCloudParamsRegistered)
            {
                const bool fade = R.VolumetricCloudsOn() && R.fVolumetricCloudsVanilla < 1.0f;
                const float v = R.fVolumetricCloudsVanilla;
                auto& thresholdOverride = rage::grmShaderInfo::getShaderParamOverride(R.CloudThresholdIdx);
                auto& biasOverride = rage::grmShaderInfo::getShaderParamOverride(R.CloudBiasIdx);
                thresholdOverride.mul = { v, 1.0f, 1.0f, 1.0f };
                thresholdOverride.add = {};
                biasOverride.mul = { v, 1.0f, 1.0f, 1.0f };
                biasOverride.add = { 1.0f - v, 0.0f, 0.0f, 0.0f };
                thresholdOverride.on = fade;
                biasOverride.on = fade;
                auto& topOverride = rage::grmShaderInfo::getShaderParamOverride(R.TopCloudIdx);
                topOverride.mul = { v, 1.0f, v, 1.0f };
                topOverride.add = { 1.0f - v, 0.0f, 0.0f, 0.0f };
                topOverride.on = fade;
            }
            // The shadows work out the clouds' coverage as Clouds.fx does (deferred_lighting_sun_under_clouds
            // patch): from the volumetric clouds' layer while they are on, otherwise from CloudShadowsCoverage
            // about a cover of 0.4 at CloudShadowsHeight. The game's threshold, bias and thickness are only
            // logged.
            float cover = std::clamp(0.4f + coverageShift, 0.02f, 1.0f);
            if (R.VolumetricCloudsOn())
            {
                // An overcast sheet's evened coverage is left out: under it the sun is weak anyway.
                cover = (std::max)(R.Cloud.coverage, 0.02f);
                deckHeight = R.Cloud.base + R.Cloud.thickness * 0.33f;
            }
            R.fCloudLastThreshold = threshold;
            R.fCloudLastBias = bias;
            R.fCloudLastThickness = thickness;

            auto noise = (R.fCloudShadows > 0.0f || R.VolumetricCloudsOn()) ? R.CloudNoiseTex() : nullptr;
            const float strength = noise ? R.fCloudShadows : 0.0f; // 0 leaves the shadows out
            const float invScale = 1.0f / R.fCloudShadowsScale;
            // The wind blows the same way all the time; only how far it has carried the noise
            // changes, wrapped to one tile so the offset keeps its precision.
            const float windX = static_cast<float>(std::fmod(R.fCloudDrift * 0.93, 1.0));
            const float windY = static_cast<float>(std::fmod(R.fCloudDrift * 0.37, 1.0));

            R.fCloudWindX = windX;
            R.fCloudWindY = windY;
            R.fCloudSeconds = seconds;
            float c197[4] = { R.fSpecularSheen, strength, deckHeight, invScale };
            float c198[4] = { windX, windY, cover, R.kCloudWeatherReach };
            float c199[4] = { 0.0f, R.fCloudShadowsSoftness, R.CloudMorphPhase(), R.kCloudMorphReach / R.fCloudShadowsScale };
            if (R.CloudShadowsDebug() == 1)
            {
                // Full cover everywhere.
                c199[0] = 1.0f;
            }
            else if (R.CloudShadowsDebug() == 2)
            {
                // Cover 1, so the coverage is close to the map itself, twenty times finer, so its
                // blotches show around the player; at the clouds' scale they spanned hundreds of
                // metres and the ground looked evenly lit.
                c198[2] = 1.0f;
                c198[3] = 0.0f;
                c197[3] *= 20.0f;
            }
            pDevice->SetPixelShaderConstantF(197, c197, 1);
            pDevice->SetPixelShaderConstantF(198, c198, 1);
            pDevice->SetPixelShaderConstantF(199, c199, 1);
            std::memcpy(R.CloudShadowConsts, c197, sizeof(c197));
            std::memcpy(R.CloudShadowConsts + 4, c198, sizeof(c198));
            std::memcpy(R.CloudShadowConsts + 8, c199, sizeof(c199));
            if (noise)
            {
                // s12 is read only by G-buffer and particle shaders, none of which draw while the
                // lights do. On s7, rage_postfx's, the sun read another texture and the shadows
                // never showed.
                // Every state: the G-buffer pass leaves texturequality's detail texture states on s12
                // (kDetailStage), and the sun read zero from the noise although it was bound.
                DWORD srgb = 0, maxMip = 0, minFilter = 0, lodBias = 0;
                pDevice->GetSamplerState(12, D3DSAMP_SRGBTEXTURE, &srgb);
                pDevice->GetSamplerState(12, D3DSAMP_MAXMIPLEVEL, &maxMip);
                pDevice->GetSamplerState(12, D3DSAMP_MINFILTER, &minFilter);
                pDevice->GetSamplerState(12, D3DSAMP_MIPMAPLODBIAS, &lodBias);
                R.CloudSamplerBefore[0] = srgb;
                R.CloudSamplerBefore[1] = maxMip;
                R.CloudSamplerBefore[2] = minFilter;
                R.CloudSamplerBefore[3] = lodBias;
                SetTextureBoth(pDevice, 12, noise);
                pDevice->SetSamplerState(12, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP);
                pDevice->SetSamplerState(12, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);
                pDevice->SetSamplerState(12, D3DSAMP_ADDRESSW, D3DTADDRESS_WRAP);
                pDevice->SetSamplerState(12, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
                pDevice->SetSamplerState(12, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
                pDevice->SetSamplerState(12, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
                pDevice->SetSamplerState(12, D3DSAMP_MAXMIPLEVEL, 0);
                pDevice->SetSamplerState(12, D3DSAMP_MIPMAPLODBIAS, 0);
                pDevice->SetSamplerState(12, D3DSAMP_MAXANISOTROPY, 1);
                pDevice->SetSamplerState(12, D3DSAMP_SRGBTEXTURE, FALSE);
                R.bCloudNoiseBound = true;
            }
        }
        // The light volumes do not read the material IDs themselves (local_light_on_skin.patch).
        // s11 is read by no game shader, and the car glass takes it over right after lighting;
        // s10 is the game's StippleTexture, which the final post fx pass reads as its colour LUT.
        if (R.mMaterialIdRT && R.mMaterialIdRT->mD3DTexture)
        {
            BindSampler(pDevice, 11, R.mMaterialIdRT->mD3DTexture, D3DTEXF_POINT);
            R.bMaterialIdBound = true;
        }

        // Indirect light, black while there is none; unbound after lighting.
        BindSampler(pDevice, 8, R.GIResult ? static_cast<IDirect3DBaseTexture9*>(R.GIResult) : R.TransparentTex(), D3DTEXF_LINEAR);
        R.bGIBound = true;

        IDirect3DBaseTexture9* tex = R.TransparentTex();
        if (R.SSRResult)
            tex = R.SSRResult;
        else if (R.SSRTex && R.SSRTex->mD3DTexture)
            tex = R.SSRTex->mD3DTexture; // cleared while SSR is off
        SetTextureBoth(pDevice, 3, tex);
        SSRTrace::Line("bind for lighting: s3 %s, ssr valid this frame %d", SSRTrace::TextureName(tex).c_str(), int(R.bSSRValidThisFrame));
        pDevice->SetSamplerState(3, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        pDevice->SetSamplerState(3, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
        pDevice->SetSamplerState(3, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
        pDevice->SetSamplerState(3, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
        pDevice->SetSamplerState(3, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    }

    // Runs as the first command of the lighting phase's list (OnBuildRenderList), before the
    // command in that list that renders AO, SSR and contact shadows, so what it binds is last
    // frame's. For the accumulated SSR that was the other target of the pair, and lighting
    // showed last frame's reflections, which swung off the car while the camera turned and came
    // back when it stopped; the contact shadows' validity and constants were a frame old too.
    // RenderPedAndVehicleFakeShadows binds this frame's once they are done.
    static void BindSSRTexture()
    {
        if (auto pDevice = rage::grcDevice::GetD3DDevice(); pDevice && !bDeviceLost)
        {
            RenderSkip::pSkipLightVolume = nullptr;
            nLightingStage = 0; // a frame that never closed its lighting leaves nothing open here
            ProfilerMark(pDevice, kProfLighting, true);
            BindLightingInputs(pDevice);
        }
    }

    static void BindSampler(IDirect3DDevice9* pDevice, DWORD slot, IDirect3DBaseTexture9* tex, DWORD filter)
    {
        SetTextureBoth(pDevice, slot, tex);
        SetSamplerStateBoth(pDevice, slot, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        SetSamplerStateBoth(pDevice, slot, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
        SetSamplerStateBoth(pDevice, slot, D3DSAMP_MAGFILTER, filter);
        SetSamplerStateBoth(pDevice, slot, D3DSAMP_MINFILTER, filter);
        SetSamplerStateBoth(pDevice, slot, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    }

    // c204 for the car glass (vehicle_glass_reflections_wet.patch): from the driver's seat in first person the glass
    // within 2.5 m of the camera, the car's own, keeps 40% of its tint; zeros (glass in reflections and mirrors, drawn
    // once the main scene is done) keep all of it.
    static void SetGlassInsideTint(IDirect3DDevice9* pDevice, bool inside)
    {
        const float tint[4] = { inside ? 0.4f : 0.0f, inside ? 2.5f * 2.5f : 0.0f, 0.0f, 0.0f };
        pDevice->SetPixelShaderConstantF(204, tint, 1);
        if (auto real = RealDevice(pDevice); real != pDevice)
            real->SetPixelShaderConstantF(204, tint, 1);
    }

    // c169-c173 in zzz_dxr_storefronts.patch: frame stamp, previous clip X/Y/W, jitter/blend/near plane.
    static constexpr DWORD kStorefrontReflectionRegister = 169;
    // Lighting releases s8 before glass, while forward draws can bind their depth texture to s12.
    static constexpr DWORD kStorefrontReflectionSampler = 8;

    static void SetStorefrontReflectionConstants(IDirect3DDevice9* device, DWORD reg, const float* data, UINT count)
    {
        device->SetPixelShaderConstantF(reg, data, count);
        if (auto real = RealDevice(device); real != device)
            real->SetPixelShaderConstantF(reg, data, count);
    }

    static void BindStorefrontReflections(IDirect3DDevice9* device)
    {
        auto& R = PostFxResources;
        UnbindStorefrontReflections(device);
        const auto& previous = FrameHistory::Previous();
        if (!R.RTReflectionsEnabled() || R.fRTGlassBlend <= 0.0f || !R.RTGlassReflectionTex || !R.RTGlassReflectionTex->mD3DTexture ||
            !FrameHistory::CanReproject(R.nRTGlassReflectionFrame) || !Upscaler::HasGlassReflectionCopy() ||
            previous.Width != FrameHistory::Current().Width || previous.Height != FrameHistory::Current().Height)
            return;

        // The helper runs after translucent draws. Project the glass world position into the last reflection texture.
        const auto& vp = previous.ViewProjectionNoJitter;
        const uint32_t frame = previous.Frame;
        const float constants[5][4] = {
            { float(frame & 2047u), float((frame >> 11) & 2047u), float(frame >> 22), -1.0f },
            { vp._11, vp._21, vp._31, vp._41 },
            { vp._12, vp._22, vp._32, vp._42 },
            { vp._14, vp._24, vp._34, vp._44 },
            { previous.JitterPixels[0] / previous.Width, previous.JitterPixels[1] / previous.Height, R.fRTGlassBlend, previous.Near }
        };
        SetStorefrontReflectionConstants(device, kStorefrontReflectionRegister, &constants[0][0], 5);
        BindSampler(device, kStorefrontReflectionSampler, R.RTGlassReflectionTex->mD3DTexture, D3DTEXF_POINT);
        R.bRTGlassBound = true;
    }

    static void UnbindStorefrontReflections(IDirect3DDevice9* device)
    {
        auto& R = PostFxResources;
        if (!R.bRTGlassBound)
            return;
        const float disabled[4] = {};
        SetStorefrontReflectionConstants(device, kStorefrontReflectionRegister + 4, disabled, 1);
        SetTextureBoth(device, kStorefrontReflectionSampler, nullptr);
        R.bRTGlassBound = false;
    }

    // Right after deferred lighting: binds this frame's camera, and the textures the fog pass
    // copies the depth and the lit opaque scene into, for the patched car glass shaders. Anything missing
    // leaves s9 empty, and the glass keeps the game's environment map.
    static void PrepareGlassReflections()
    {
        auto& R = PostFxResources;
        auto pDevice = rage::grcDevice::GetD3DDevice();
        if (!pDevice)
            return;
        SetLightingStage(pDevice, 0);
        if (bDeviceLost)
            return;
        ProfilerMark(pDevice, kProfLighting, false);

        if (R.bContactBound)
        {
            SetTextureBoth(pDevice, 9, nullptr);
            R.bContactBound = false;
        }
        if (R.bGIBound)
        {
            SetTextureBoth(pDevice, 8, nullptr);
            R.bGIBound = false;
        }
        if (R.bMaterialIdBound)
        {
            SetTextureBoth(pDevice, 11, nullptr);
            R.bMaterialIdBound = false;
        }
        if (R.bSpecularBound)
        {
            SetTextureBoth(pDevice, 13, nullptr);
            R.bSpecularBound = false;
        }
        if (R.bCloudNoiseBound)
        {
            // Whether the noise was still there once the lights were drawn, for the log.
            IDirect3DBaseTexture9* bound = nullptr;
            pDevice->GetTexture(12, &bound);
            R.bCloudNoiseSurvived = bound && bound == R.CloudNoiseTexture;
            SAFE_RELEASE(bound);
            SetTextureBoth(pDevice, 12, nullptr);
            R.bCloudNoiseBound = false;
        }
        // Lights drawn for other views (reflections, mirrors) must not march with this camera,
        // nor light skin by this view's material IDs.
        const float noLocalContactShadows[4] = {};
        pDevice->SetPixelShaderConstantF(203, noLocalContactShadows, 1);
        R.bLocalContactPass = false;
        VehicleBoxShadows::Off(pDevice);
        DepthBoundsOff(pDevice);
        pDevice->SetPixelShaderConstantF(201, noLocalContactShadows, 1);
        pDevice->SetPixelShaderConstantF(205, noLocalContactShadows, 1);
        pDevice->SetPixelShaderConstantF(197, noLocalContactShadows, 1);
        pDevice->SetPixelShaderConstantF(200, noLocalContactShadows, 1);
        pDevice->SetPixelShaderConstantF(165, noLocalContactShadows, 1);
        SetGlassInsideTint(pDevice, FirstPersonInVehicle());

        bool ok = R.bGlassFrameValid && R.bGlassReflections && R.SSREnabled() && R.PreAlphaDepthCopyRT &&
                  R.PreAlphaDepthCopyRT->mD3DTexture && R.SSRHistoryTex && R.SSRHistoryTex->mD3DTexture;
        R.bGlassFrameValid = false;

        if (ok && !R.GlassParamsTex)
            ok = SUCCEEDED(RealDevice(pDevice)->CreateTexture(5, 1, 1, D3DUSAGE_DYNAMIC, D3DFMT_A32B32G32R32F, D3DPOOL_DEFAULT, &R.GlassParamsTex, nullptr));
        if (ok)
        {
            D3DLOCKED_RECT locked = {};
            ok = SUCCEEDED(R.GlassParamsTex->LockRect(0, &locked, nullptr, D3DLOCK_DISCARD));
            if (ok)
            {
                // A32B32G32R32F stores each texel as r, g, b, a floats.
                memcpy(locked.pBits, R.GlassParams, sizeof(R.GlassParams));
                R.GlassParamsTex->UnlockRect(0);
            }
        }

        if (ok)
        {
            BindSampler(pDevice, 9, R.GlassParamsTex, D3DTEXF_POINT);
            BindSampler(pDevice, 11, R.PreAlphaDepthCopyRT->mD3DTexture, D3DTEXF_POINT);
            BindSampler(pDevice, 13, R.SSRHistoryTex->mD3DTexture, D3DTEXF_LINEAR);
            R.bGlassBound = true;
        }
        else
            UnbindGlassReflections();
        BindStorefrontReflections(pDevice);
    }

    // Once the main scene is done, so car glass drawn by other render phases (reflections,
    // mirrors) never marches with this camera's data.
    static void UnbindGlassReflections()
    {
        auto& R = PostFxResources;
        auto pDevice = rage::grcDevice::GetD3DDevice();
        if (!pDevice)
            return;
        if (R.bGlassBound)
        {
            SetTextureBoth(pDevice, 9, nullptr);
            SetTextureBoth(pDevice, 11, nullptr);
            SetTextureBoth(pDevice, 13, nullptr);
            R.bGlassBound = false;
        }
        UnbindStorefrontReflections(pDevice);
    }

    PostFX()
    {
        FusionFix::onInitEventAsync() += []()
        {
            if (GetD3DX9_43DLL())
            {
                PostFxResources.Readini();
                PostFxResources.RegisterCloudParams();
                RegisterPbrSkyParams();
                FusionFix::onEndScene() += []()
                {
                    AerialPerspectiveEndFrame(rage::grcDevice::GetD3DDevice());
                };
                FrameGeneration::SetSharpener(SharpenShownFrame);

                auto pattern = find_pattern("E8 ? ? ? ? 8B 4F ? E8 ? ? ? ? 8B 4F ? E8 ? ? ? ? 5F", "E8 ? ? ? ? 8B 4F ? E8 ? ? ? ? 8B 4F ? E8 ? ? ? ? 33 C0");
                hbDrawPrimitivePostFX.fun = injector::MakeCALL(pattern.get_first(0), DrawPrimitivePostFX).get();

                pattern = find_pattern("E8 ? ? ? ? 8D 44 24 ? 50 8B CF E8 ? ? ? ? 8D 84 24", "E8 ? ? ? ? 8D 44 24 ? 50 8B CE E8 ? ? ? ? 8D 8C 24 ? ? ? ? 51 8B CE E8 ? ? ? ? 8D 94 24");
                hbDrawSkyHook.fun = injector::MakeCALL(pattern.get_first(0), DrawSky).get();

                pattern = hook::pattern("57 8B CE E8 ? ? ? ? 84 C0 0F 84 ? ? ? ? F3 0F 10 8E D0 02 00 00");
                if (!pattern.empty())
                    hbSkyMoonScissor.fun = injector::MakeCALL(pattern.get_first(3), SkyMoonScissor).get();

                pattern = hook::pattern("6A 00 6A 00 6A 00 6A 00 6A 03 57 E8 ? ? ? ? 5F 5E 8B E5 5D C3");
                if (!pattern.empty())
                    hbDrawSkyReflection.fun = injector::MakeCALL(pattern.get_first(11), DrawSkyReflection).get();

                pattern = find_pattern("E8 ? ? ? ? 6A ? FF B7 ? ? ? ? 8B CF FF 77 ? E8 ? ? ? ? 5F", "E8 ? ? ? ? 8B 8E ? ? ? ? 8B 56 ? 6A ? 51");
                hbDrawCallPostFX.fun = injector::MakeCALL(pattern.get_first(0), DrawCallPostFX).get();

                // Downsampling of the scene for bloom and exposure, the first pass of the game's post processing
                pattern = hook::pattern("6A 00 FF B7 ? ? ? ? FF 77 18 E8 ? ? ? ? FF 77 18 8B 4F 60");
                if (!pattern.empty())
                    hbDrawCallDownsample.fun = injector::MakeCALL(pattern.get_first(11), DrawCallDownsample).get();
                else
                {
                    pattern = hook::pattern("8B 46 18 6A 00 52 50 8B CE E8 ? ? ? ? 8B 4E 18 8B 46 60");
                    if (!pattern.empty())
                        hbDrawCallDownsample.fun = injector::MakeCALL(pattern.get_first(9), DrawCallDownsample).get();
                }

                pattern = find_pattern("55 8B EC 83 E4 F0 81 EC D8 00 00 00 56 57 E8 ? ? ? ?");
                if (!pattern.empty())
                    shWaterRender = safetyhook::create_inline(pattern.get_first(0), WaterRenderHook);

                pattern = find_pattern("F3 0F 10 05 ? ? ? ? F3 0F 11 44 24 08 FF 74 24 08");
                if (!pattern.empty())
                    PostFxResources.pWaterLevel = *pattern.get_first<const float*>(4);

                {
                    CRenderPhaseDeferredLighting_LightsToScreen::OnAfterCopyLight() += OnAfterCopyLight;
                    InstallShaftHooks();
                    InstallLocalContactLightHook();
                    VehicleBoxShadows::Install();
                    InstallShaftLoopProfiler();
                    InstallPedSkinHooks();
                    CRenderPhaseDeferredLighting_LightsToScreen::OnBuildRenderList() += []()
                    {
                        if (PostFxResources.SSREnabled() || PostFxResources.RTWaterFlags())
                            UpdateReflectionWaterLevel();
                        PostFxResources.bInteriorScene = Natives::IsInteriorScene();
                        PostFxResources.bPlayerInCar = CPlayer::findPlayerCar && CPlayer::findPlayerCar() != 0;
                        auto cb = new T_CB_Generic_NoArgs(BindSSRTexture);
                        if (cb)
                            cb->Append();
                    };
                    CRenderPhaseDeferredLighting_LightsToScreen::OnAfterBuildRenderList() += []()
                    {
                        auto cb = new T_CB_Generic_NoArgs(PrepareGlassReflections);
                        if (cb)
                            cb->Append();
                    };
                }

                // The fog pass takes the pre-alpha depth copy and SSR's scene history, so it is
                // hooked whatever EnablePreAlphaDepth says; without it SSR never saw the scene.
                {
                    pattern = hook::pattern("FF B6 ? ? ? ? 6A ? E8 ? ? ? ? 5E 8B E5 5D C3");
                    if (!pattern.empty())
                    {
                        hbDrawCallFog.fun = injector::MakeCALL(pattern.get_first(8), DrawCallFog).get();
                    }
                    else
                    {
                        pattern = hook::pattern("6A ? 8B CE E8 ? ? ? ? 5E 8B E5");
                        hbDrawCallFog.fun = injector::MakeCALL(pattern.get_first(4), DrawCallFog).get();
                    }
                }

                pattern = find_pattern("55 8B EC 83 E4 ? 8B 0D ? ? ? ? 8B 15 ? ? ? ? 8B 41", "55 8B EC 83 E4 ? 8B 0D ? ? ? ? 8B 41 ? 8B 15");
                RenderPedAndVehicleFakeShadowsInlineHook = safetyhook::create_inline(pattern.get_first(0), RenderPedAndVehicleFakeShadows); 
            }
        };
    }
} PostFX;
