module;

#include <common.hxx>
#include <d3dx9tex.h>
#include <algorithm>
#include <cmath>

export module reflectionmsaa;

import common;
import comvars;
import d3dx9_43;
import settings;
import screenquad;
import postfxstate;

#ifndef SAFE_RELEASE
#define SAFE_RELEASE(p) { if (p) { (p)->Release(); (p)=NULL; } }
#endif

#define IDR_RefMipBlur_VS 130
#define IDR_RefMipBlur_PS 131

bool bDrawReflections = false;

bool* g_bRenderInteriorReflection = nullptr;

class ReflectionMSAA
{
private:
    struct VertexFormat
    {
        float Pos[3];
        float TexCoord[2];
    };

    static inline IDirect3DVertexBuffer9* mQuadVertexBuffer;
    static inline IDirect3DVertexDeclaration9* mQuadVertexDecl;

    // Game render targets
    static inline rage::grcRenderTargetPC* ReflectionMapColourRT = nullptr;

    // Shaders
    static inline IDirect3DVertexShader9* RefMipBlur_VS = nullptr;
    static inline IDirect3DPixelShader9* RefMipBlur_PS = nullptr;

    static void __fastcall OnDeviceLost()
    {
        ReflectionMapColourRT = nullptr;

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
    }

    static void __fastcall OnDeviceReset()
    {
        auto pDevice = rage::grcDevice::GetD3DDevice();
        if (!pDevice)
            return;

        ReflectionMapColourRT = rage::grcTextureFactoryPC::GetRTByName("REFLECTION_MAP_COLOUR");

        // Create vertex declaration
        if (!mQuadVertexDecl)
        {
            D3DVERTEXELEMENT9 VertexDeclElements[] =
            {
                {0, 0,  D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
                {0, 12, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0},
                D3DDECL_END()
            };

            if (FAILED(pDevice->CreateVertexDeclaration(VertexDeclElements, &mQuadVertexDecl)))
            {
                mQuadVertexDecl = nullptr;
                return;
            }
        }

        // Create and fill the fullscreen-quad VB
        if (!mQuadVertexBuffer)
        {
            if (FAILED(RageDirect3DDevice9::RealDevice(pDevice)->CreateVertexBuffer(6 * sizeof(VertexFormat), 0, 0, D3DPOOL_DEFAULT, &mQuadVertexBuffer, nullptr)) || !mQuadVertexBuffer)
            {
                mQuadVertexBuffer = nullptr;
                return;
            }

            VertexFormat* VertexData = nullptr;
            if (FAILED(mQuadVertexBuffer->Lock(0, 0, reinterpret_cast<void**>(&VertexData), 0)) || !VertexData)
            {
                mQuadVertexBuffer->Release();
                mQuadVertexBuffer = nullptr;
                return;
            }

            VertexData[0] = { 0.0f, 1.0f, 0.0f, 0.0f, 0.0f };
            VertexData[1] = { 0.0f, 0.0f, 0.0f, 0.0f, 1.0f };
            VertexData[2] = { 1.0f, 1.0f, 0.0f, 1.0f, 0.0f };
            VertexData[3] = { 0.0f, 0.0f, 0.0f, 0.0f, 1.0f };
            VertexData[4] = { 1.0f, 0.0f, 0.0f, 1.0f, 1.0f };
            VertexData[5] = { 1.0f, 1.0f, 0.0f, 1.0f, 0.0f };

            mQuadVertexBuffer->Unlock();
        }
    }

    static void OnBeforeGBuffer()
    {
        static auto resolution = FusionFixSettings.GetRef("PREF_REFLECTION_RESOLUTION");
        const bool interior = g_bRenderInteriorReflection && *g_bRenderInteriorReflection;
        if (!interior && !(bDrawReflections && resolution && resolution->get()))
            return;

        auto device = rage::grcDevice::GetD3DDevice();
        if (!device || rage::grcDevice::IsDeviceLost() || !ReflectionMapColourRT || !ReflectionMapColourRT->mD3DTexture ||
            !RefMipBlur_VS || !RefMipBlur_PS || !mQuadVertexDecl || !mQuadVertexBuffer)
            return;
        auto texture = ReflectionMapColourRT->mD3DTexture;
        const UINT levels = std::min<UINT>(ReflectionMapColourRT->mLevels, texture->GetLevelCount());
        if (levels < 2) return;

        using namespace PostFxPass;
        auto real = RageDirect3DDevice9::RealDevice(device);
        SavedSamplerRange<0, 1> sampler(device);
        SavedVertexInput input(real);
        SavedShaders shaders(real);
        SavedPixelConstants<206, 1> constants(real);
        AppliedRenderStates states(real, kSSRRenderStates, StateScope::DirectDraw);
        float previousOffset[4]{};
        if (!sampler.saved || !input || !shaders.saved || !constants.saved || !states ||
            FAILED(real->GetVertexShaderConstantF(238, previousOffset, 1)))
            return;

        SavedFrameTargets targets(real);
        if (!targets.DetachSecondary() || FAILED(real->SetVertexDeclaration(mQuadVertexDecl)) ||
            FAILED(real->SetStreamSource(0, mQuadVertexBuffer, 0, sizeof(VertexFormat))) ||
            FAILED(real->SetVertexShader(RefMipBlur_VS)) || FAILED(real->SetPixelShader(RefMipBlur_PS)) ||
            !SetDataSamplerStates(device, 0, D3DTEXF_LINEAR, D3DTADDRESS_CLAMP, D3DTEXF_LINEAR))
            return;

        // The opaque downsample overwrites the entire destination mip.
        // Its only input is the previous level, including for interiors.
        UINT width = ReflectionMapColourRT->mWidth, height = ReflectionMapColourRT->mHeight;
        for (UINT level = 1; level < levels; ++level)
        {
            IDirect3DSurface9* surface = nullptr;
            if (FAILED(texture->GetSurfaceLevel(level, &surface)) || !surface)
                break;
            const HRESULT bound = real->SetRenderTarget(0, surface);
            surface->Release();
            if (FAILED(bound)) break;

            width = std::max(1u, width / 2);
            height = std::max(1u, height / 2);
            const float offset[4] = { 0.5f / width, 0.5f / height, 0.0f, 0.0f };
            const float gain = std::sqrt(std::sqrt(1.0f / float(level + 1)));
            const float params[4] = { 1.0f, 1.0f, float(level - 1), gain };
            if (FAILED(real->SetVertexShaderConstantF(238, offset, 1)) ||
                FAILED(real->SetPixelShaderConstantF(206, params, 1)) ||
                !RageDirect3DDevice9::SetTextureBoth(device, 0, texture) ||
                FAILED(real->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 2)))
                break;
        }
        // The previous target can itself be a level of this texture.
        RageDirect3DDevice9::SetTextureBoth(device, 0, nullptr);
        real->SetVertexShaderConstantF(238, previousOffset, 1);
    }

    static void Init()
    {
        static bool bInitialized = false;
        if (bInitialized)
            return;

        auto pDevice = rage::grcDevice::GetD3DDevice();
        if (!pDevice)
            return;

        auto OnLostCB = rage::grcDevice::Functor0(NULL, OnDeviceLost, NULL, 0);
        auto OnResetCB = rage::grcDevice::Functor0(NULL, OnDeviceReset, NULL, 0);
        rage::grcDevice::RegisterDeviceCallbacks(OnLostCB, OnResetCB);

        HMODULE hm = NULL;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&Init, &hm);

        ID3DXBuffer* bf1 = nullptr;
        ID3DXBuffer* bf2 = nullptr;

        // Shader ASM
        if (!RefMipBlur_VS)
        {
            if (D3DXAssembleShaderFromResourceW(hm, MAKEINTRESOURCEW(IDR_RefMipBlur_VS), NULL, NULL, 0, &bf1, &bf2) == S_OK)
            {
                if (pDevice->CreateVertexShader((DWORD*)bf1->GetBufferPointer(), &RefMipBlur_VS) != S_OK || !RefMipBlur_VS)
                    SAFE_RELEASE(RefMipBlur_VS);
                SAFE_RELEASE(bf1);
                SAFE_RELEASE(bf2);
            }
        }

        if (!RefMipBlur_PS)
        {
            if (D3DXAssembleShaderFromResourceW(hm, MAKEINTRESOURCEW(IDR_RefMipBlur_PS), NULL, NULL, 0, &bf1, &bf2) == S_OK)
            {
                if (pDevice->CreatePixelShader((DWORD*)bf1->GetBufferPointer(), &RefMipBlur_PS) != S_OK || !RefMipBlur_PS)
                    SAFE_RELEASE(RefMipBlur_PS);
                SAFE_RELEASE(bf1);
                SAFE_RELEASE(bf2);
            }
        }

        OnDeviceReset();

        bInitialized = true;
    }
public:
    ReflectionMSAA()
    {
        FusionFix::onInitEventAsync() += []()
        {
            CIniReader iniReader("");

            // [EXPERIMENTAL]
            static int nReflectionMSAAQuality = std::clamp(iniReader.ReadInteger("EXPERIMENTAL", "ReflectionMSAAQuality", 0), 0, 8);

            if (nReflectionMSAAQuality > 0 && nReflectionMSAAQuality != 6 && nReflectionMSAAQuality % 2 == 0)
            {
                if (GetD3DX9_43DLL())
                {
                    // Mirrors
                    auto pattern = hook::pattern("C7 44 24 ? ? ? ? ? BF ? ? ? ? C7 44 24 ? ? ? ? ? E8 ? ? ? ? 8B 4C 24");
                    if (!pattern.empty())
                    {
                        injector::WriteMemory(pattern.count(2).get(0).get<void*>(4), nReflectionMSAAQuality, true);
                        injector::WriteMemory(pattern.count(2).get(1).get<void*>(4), nReflectionMSAAQuality, true);
                    }
                    else
                    {
                        pattern = hook::pattern("C7 44 24 ? ? ? ? ? BF ? ? ? ? C7 44 24 ? ? ? ? ? E8 ? ? ? ? 83 C4 ? 84 C0 74");
                        injector::WriteMemory(pattern.get_first(4), nReflectionMSAAQuality, true);

                        pattern = hook::pattern("89 5C 24 ? BF ? ? ? ? C7 44 24");
                        injector::MakeNOP(pattern.get_first(0), 4, true);
                        static auto CMirrors_Init_Hook = safetyhook::create_mid(pattern.get_first(0), [](SafetyHookContext& regs)
                        {
                            *(int*)(regs.esp + 0x54 - 0x2C) = nReflectionMSAAQuality;
                        });
                    }

                    // Water
                    pattern = hook::pattern("C7 44 24 ? ? ? ? ? C7 44 24 ? ? ? ? ? 8B 01 6A ? 68 ? ? ? ? FF 50 ? 8B 0D ? ? ? ? 89 44 24");
                    if (!pattern.empty())
                    {
                        injector::WriteMemory(pattern.get_first(4), nReflectionMSAAQuality, true);
                    }
                    else
                    {
                        pattern = hook::pattern("89 5C 24 ? C7 44 24 ? ? ? ? ? 8B 11 8B 52 ? 6A ? 68 ? ? ? ? FF D2 8B 0D ? ? ? ? 8D 54 24");
                        injector::MakeNOP(pattern.get_first(0), 4, true);
                        static auto CViewport3DScene_CreateRenderPhases_Hook1 = safetyhook::create_mid(pattern.get_first(0), [](SafetyHookContext& regs)
                        {
                            *(int*)(regs.esp + 0xB8 - 0x80) = nReflectionMSAAQuality;
                        });
                    }

                    // Paraboloid
                    pattern = hook::pattern("C7 44 24 ? ? ? ? ? 78");
                    if (!pattern.empty())
                    {
                        injector::WriteMemory(pattern.get_first(4), nReflectionMSAAQuality, true);
                    }
                    else
                    {
                        pattern = hook::pattern("89 5C 24 ? 7C ? BE");
                        injector::MakeNOP(pattern.get_first(0), 4, true);
                        static auto CViewport3DScene_CreateRenderPhases_Hook2 = safetyhook::create_mid(pattern.get_first(0), [](SafetyHookContext& regs)
                        {
                            *(int*)(regs.esp + 0xA8 - 0x80) = nReflectionMSAAQuality;
                        });
                    }

                    pattern = find_pattern("80 3D ? ? ? ? ? 57 8B F9 75 ? 80 3D", "80 3D ? ? ? ? ? 55 8B E9 75 ? 80 3D");
                    static auto CRenderPhaseReflection_BuildDrawList_Hook1 = safetyhook::create_mid(pattern.get_first(0), [](SafetyHookContext& regs)
                    {
                        bDrawReflections = false;
                    });

                    pattern = find_pattern("C3 53 55 56 6A", "C3 56 57 6A ? 6A ? 89 2D");
                    static auto CRenderPhaseReflection_BuildDrawList_Hook2 = safetyhook::create_mid(pattern.get_first(1), [](SafetyHookContext& regs)
                    {
                        bDrawReflections = true;
                    });

                    pattern = find_pattern("C6 05 ? ? ? ? ? 8B 97", "C6 05 ? ? ? ? ? 8B 8E ? ? ? ? 85 C9");
                    g_bRenderInteriorReflection = *pattern.get_first<bool*>(2);

                    // Skip game's reflection mip and blur pass (Exterior & interior)
                    pattern = find_pattern("0F 8E ? ? ? ? 8D 49 ? 6A ? 6A", "0F 8E ? ? ? ? EB ? 8D 49 ? 6A ? 6A");
                    injector::WriteMemory<uint16_t>(pattern.get_first(0), 0xE990, true);

                    pattern = hook::pattern("0F 8E ? ? ? ? C7 44 24 ? ? ? ? ? 6A");
                    injector::WriteMemory<uint16_t>(pattern.get_first(0), 0xE990, true);

                    // Our custom reflection mip and blur pass to work around MSAA/mip problem
                    CRenderPhaseDeferredLighting_SceneToGBuffer::OnBuildRenderList() += []()
                    {
                        Init();

                        auto mBeforeGBufferCB = new T_CB_Generic_NoArgs(OnBeforeGBuffer);
                        if (mBeforeGBufferCB)
                            mBeforeGBufferCB->Append();
                    };
                }
            }
        };
    }
} ReflectionMSAA;