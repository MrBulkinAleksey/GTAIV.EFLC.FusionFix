module;

#include <common.hxx>
#include <d3dx9.h>

export module consolegamma;

import common;
import comvars;
import d3dx9_43;
import screenquad;
import settings;

#define IDR_CONSOLEGAMMA 134

export class ConsoleGamma
{
public:
    static inline int nConsoleGammaMode = 0;

private:
    template <typename T>
    static void SafeRelease(T*& p)
    {
        if (p)
        {
            p->Release();

            p = nullptr;
        }
    }

    struct BackBufferInfo
    {
        D3DFORMAT format = D3DFMT_UNKNOWN;
        UINT width = 0;
        UINT height = 0;
    };

    static inline BackBufferInfo backBufferInfo{};

    static inline rage::grcRenderTargetPC* pSceneRT = nullptr;
    static inline IDirect3DTexture9* pSceneTex = nullptr;
    static inline IDirect3DSurface9* pSceneSurf = nullptr;
    static inline ID3DXEffect* pEffect = nullptr;

    static inline D3DXHANDLE hInputTex2D = nullptr;
    static inline D3DXHANDLE hScreenSize = nullptr;
    static inline int frameMode = 0;
    static inline D3DXHANDLE hTechniqueBlitXenonGamma = nullptr;
    static inline D3DXHANDLE hTechniqueBlitCellGamma = nullptr;

    static IDirect3DSurface9* GetRealBackBuffer(IDirect3DDevice9* device)
    {
        IDirect3DSurface9* backBuffer = nullptr;
        if (!device)
            return backBuffer;

        IDirect3DSwapChain9* swapChain = nullptr;
        if (SUCCEEDED(device->GetSwapChain(0, &swapChain)) && swapChain)
        {
            swapChain->GetBackBuffer(0, D3DBACKBUFFER_TYPE_MONO, &backBuffer);

            swapChain->Release();
        }

        return backBuffer;
    }

    static bool LoadEffectFile(IDirect3DDevice9* device)
    {
        if (pEffect)
            return true;

        HMODULE hModule = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&LoadEffectFile, &hModule);

        HRSRC hRes = FindResourceW(hModule, MAKEINTRESOURCEW(IDR_CONSOLEGAMMA), RT_RCDATA);
        if (!hRes)
        {
            OutputDebugStringA("ConsoleGamma: Failed to find effect file\n");

            return false;
        }

        HGLOBAL hGlob = LoadResource(hModule, hRes);
        if (!hGlob)
        {
            OutputDebugStringA("ConsoleGamma: Failed to load effect file\n");

            return false;
        }

        const void* pData = LockResource(hGlob);
        DWORD dataSize = SizeofResource(hModule, hRes);
        if (!pData || !dataSize)
        {
            OutputDebugStringA("ConsoleGamma: Effect file is empty\n");

            return false;
        }

        ID3DXBuffer* errors = nullptr;
        HRESULT hResult = D3DXCreateEffect(device, pData, dataSize, nullptr, nullptr, D3DXFX_LARGEADDRESSAWARE, nullptr, &pEffect, &errors);
        if (FAILED(hResult) || !pEffect)
        {
            if (errors)
            {
                OutputDebugStringA((const char*)errors->GetBufferPointer());

                errors->Release();
            }

            SafeRelease(pEffect);
            OutputDebugStringA("ConsoleGamma: Failed to load effect\n");

            return false;
        }

        SafeRelease(errors);
        hInputTex2D = pEffect->GetParameterByName(nullptr, "InputTex2D");
        hScreenSize = pEffect->GetParameterByName(nullptr, "globalScreenSize");
        hTechniqueBlitXenonGamma = pEffect->GetTechniqueByName("BlitXenonGamma");
        hTechniqueBlitCellGamma = pEffect->GetTechniqueByName("BlitCellGamma");
        if (!hInputTex2D || !hScreenSize || !hTechniqueBlitXenonGamma || !hTechniqueBlitCellGamma)
        {
            SafeRelease(pEffect);

            return false;
        }

        pEffect->ValidateTechnique(hTechniqueBlitXenonGamma);
        pEffect->ValidateTechnique(hTechniqueBlitCellGamma);

        return true;
    }

    static bool CreateSceneTexture(IDirect3DDevice9* device)
    {
        if (pSceneRT)
            return true;

        IDirect3DSurface9* backBuffer = GetRealBackBuffer(device);
        if (!backBuffer)
            return false;

        D3DSURFACE_DESC backBufferDesc{};
        if (FAILED(backBuffer->GetDesc(&backBufferDesc)))
        {
            backBuffer->Release();

            return false;
        }

        backBufferInfo.width = backBufferDesc.Width;
        backBufferInfo.height = backBufferDesc.Height;
        backBufferInfo.format = backBufferDesc.Format;

        backBuffer->Release();

        auto renderTargetDesc = rage::OwnRenderTargetDesc(rage::getEngineTextureFormat(backBufferInfo.format));

        // The back buffer is 16-bit float with HDR output
        auto bitsPerPixel = backBufferInfo.format == D3DFMT_A16B16G16R16F ? 64 : 32;
        auto* renderTarget = rage::CreateEmptyRenderTarget("ConsoleGammaScene", backBufferInfo.width, backBufferInfo.height, bitsPerPixel, renderTargetDesc);

        if (!renderTarget)
            return false;

        pSceneRT = renderTarget;

        if (!pSceneRT->mD3DTexture)
        {
            pSceneRT->Destroy();

            pSceneRT = nullptr;

            return false;
        }

        pSceneTex = pSceneRT->mD3DTexture;

        if (FAILED(pSceneTex->GetSurfaceLevel(0, &pSceneSurf)))
        {
            pSceneRT->Destroy();

            pSceneRT = nullptr;
            pSceneTex = nullptr;

            return false;
        }

        return true;
    }

    static void ReleaseSceneTexture()
    {
        SafeRelease(pSceneSurf);

        pSceneTex = nullptr;

        if (pSceneRT)
        {
            pSceneRT->Destroy();

            pSceneRT = nullptr;
        }
    }

    static bool Render(IDirect3DDevice9* device, int mode)
    {
        if (!device || !LoadEffectFile(device) || !CreateSceneTexture(device)) return false;

        IDirect3DSurface9* target = nullptr;
        if (FAILED(device->GetRenderTarget(0, &target)) || !target) return false;
        const HRESULT copied = device->StretchRect(target, nullptr, pSceneSurf, nullptr, D3DTEXF_POINT);
        target->Release();
        if (FAILED(copied)) return false;

        SavedVertexInput input(device);
        if (!input || FAILED(device->SetFVF(kScreenVertexFVF))) return false;
        const auto technique = mode == 1 ? hTechniqueBlitXenonGamma : hTechniqueBlitCellGamma;
        const float width = float(backBufferInfo.width), height = float(backBufferInfo.height);
        const D3DXVECTOR4 size(width, height, 1.0f / width, 1.0f / height);
        UINT passes = 0;
        if (FAILED(pEffect->SetTechnique(technique)) || FAILED(pEffect->SetTexture(hInputTex2D, pSceneTex)) ||
            FAILED(pEffect->SetVector(hScreenSize, &size)) || FAILED(pEffect->Begin(&passes, 0)))
            return false;

        bool drawn = false;
        if (passes && SUCCEEDED(pEffect->BeginPass(0)))
        {
            drawn = RageDirect3DDevice9::SetTextureBoth(device, 0, pSceneTex) &&
                SUCCEEDED(ScreenQuad::Full(width, height).Draw(device));
            if (FAILED(pEffect->EndPass())) drawn = false;
        }
        return SUCCEEDED(pEffect->End()) && drawn;
    }

public:
    // Only replay a pass that succeeded on the frame including the HUD.
    static bool Apply(IDirect3DDevice9* device)
    {
        return frameMode > 0 && Render(device, frameMode);
    }

    static bool FrameNeedsGamma()
    {
        return frameMode != 0;
    }

private:
    static void Shutdown()
    {
        SafeRelease(pEffect);
        ReleaseSceneTexture();

        hInputTex2D = nullptr;
        hScreenSize = nullptr;
        frameMode = 0;
        hTechniqueBlitXenonGamma = nullptr;
        hTechniqueBlitCellGamma = nullptr;
    }

public:
    ConsoleGamma()
    {
        FusionFix::onInitEventAsync() += []()
        {
            auto ConsoleGamma = FusionFixSettings.GetRef("PREF_CONSOLE_GAMMA");
            nConsoleGammaMode = ConsoleGamma->get();

            FusionFixSettings.SetCallback("PREF_CONSOLE_GAMMA", [](int32_t value)
            {
                nConsoleGammaMode = value;
            });

            FusionFix::onEndScene() += []()
            {
                frameMode = nConsoleGammaMode;
                if (frameMode && !Render(rage::grcDevice::GetD3DDevice(), frameMode))
                    frameMode = -1;
            };

            FusionFix::onBeforeReset() += []()
            {
                ConsoleGamma::Shutdown();
            };
        };
    }
} ConsoleGamma;