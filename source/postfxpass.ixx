module;

#include <common.hxx>
#include "d3d9_raster.hpp"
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
#include <type_traits>
#include <unordered_map>
#include "FusionLog.hpp"

export module postfxpass;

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
export import postfxstate;
import ssrtrace;

#ifndef SAFE_RELEASE
#define SAFE_RELEASE(p) { if (p) { (p)->Release(); (p)=NULL; } }
#endif

using RageDirect3DDevice9::RealDevice;
using RageDirect3DDevice9::SetTextureBoth;
using RageDirect3DDevice9::SetSamplerStateBoth;
using namespace PostFxProfiler;

// What the post fx passes share: the state they save and put back around their draws, the binding of their
// effects' samplers and constants, the camera parameters the screen space effects take, and their depth.
namespace PostFxPass
{
    export template<size_t N, D3DFORMAT Format>
    bool EnsurePassTargets(IDirect3DDevice9* device, PostFxResource::PassTargets<N, Format>& group, UINT width, UINT height)
    {
        if (!width || !height) return false;
        if (group.width == width && group.height == height) return true;
        if (PassTargetCoolingDown(group.failedAt)) return false;
        group.Release();
        for (auto& target : group.targets)
        {
            if (CreatePassTarget(device, width, height, target.texture, target.surface, Format)) continue;
            group.Release();
            group.failedAt = PassTargetFailureTime();
            return false;
        }
        group.width = width;
        group.height = height;
        return true;
    }

    // Clear effect references before releasing or replacing a layout.
    // D3DX retains its texture parameters after End, even across techniques.
    export template<class Layout>
    bool PrepareScreenTargets(IDirect3DDevice9* device, PostFxResource::ScreenTargets<Layout>& work, const Layout& plan)
    {
        if (plan.size[0].width) work.handoff = {};
        if (work.layout != plan)
        {
            // A settings change can replace the guide outside a scene
            // resize. Retry next frame without releasing an active copy.
            if constexpr (std::is_same_v<Layout, PostFxResource::ReflectionLayout>)
            {
                if (work.layout.ReplacesGuide(plan) &&
                    !Upscaler::TargetCopiesComplete(work.targets[work.layout.GuideSlot()].texture))
                {
                    work.historyFrame = 0;
                    return false;
                }
            }
            auto& R = PostFxResources;
            if constexpr (std::is_same_v<Layout, PostFxResource::OcclusionLayout>)
            {
                const auto& h = R.AOEffectHandles;
                if (R.AOEffect)
                    for (auto handle : { h.AOTexture2D, h.AOHistoryTex2D, h.AOCamDepthTexture2D })
                        if (handle) R.AOEffect->SetTexture(handle, nullptr);
            }
            else
            {
                const auto& h = R.SSREffectHandles;
                if (R.SSREffect)
                {
                    for (auto handle : { h.SSRResultTex2D, h.SSRAccumTex2D })
                        if (handle) R.SSREffect->SetTexture(handle, nullptr);
                    // Lighting runs between the opaque and water marches.
                    // Replacing a GI or contact target must leave the
                    // current half-resolution reflection depth bound.
                    if constexpr (std::is_same_v<Layout, PostFxResource::ReflectionLayout>)
                    {
                        for (auto handle : { h.SSRHitDistTex2D, h.SSRFallbackTex2D, h.MarchDepthTex2D, h.vehicleGlassTex })
                            if (handle) R.SSREffect->SetTexture(handle, nullptr);
                    }
                    else
                    {
                        for (auto handle : { h.GIPrevTex2D, h.ContactInTex2D, h.ContactHistTex2D })
                            if (handle) R.SSREffect->SetTexture(handle, nullptr);
                    }
                }
            }
            for (int i = 0; i < Layout::Count; ++i)
                if (work.layout.size[i] != plan.size[i]) work.targets[i].Release();
            work.layout = plan;
            work.historyFrame = work.failedAt = 0;
            work.historyIndex = 0;
            work.handoff = {};
        }
        else if (!work.failedAt || PassTargetCoolingDown(work.failedAt))
        {
            for (int i = 0; i < Layout::Count; ++i)
                if (plan.Required(i) && plan.size[i].width && !work.targets[i].surface) return false;
            return work.targets[0].surface != nullptr;
        }

        work.failedAt = 0;
        using Format = PostFxResource::ScreenFormat;
        auto ensure = [&](int i)
        {
            const auto size = plan.size[i];
            auto& target = work.targets[i];
            if (target.surface) return true;
            const auto format = size.format == Format::L8 ? D3DFMT_L8 :
                                size.format == Format::R16F ? D3DFMT_R16F :
                                size.format == Format::R32F ? D3DFMT_R32F : D3DFMT_A16B16G16R16F;
            if (CreatePassTarget(device, size.width, size.height, target.texture, target.surface, format, size.levels))
            {
                UINT level = 1;
                for (; level < size.levels; ++level)
                {
                    IDirect3DSurface9* mip = nullptr;
                    if (FAILED(target.texture->GetSurfaceLevel(level, &mip)) || !mip) break;
                    target.mips.push_back(mip);
                }
                if (level == size.levels) return true;
                target.Release();
            }
            return false;
        };

        static_assert(Layout::History1 == Layout::History0 + 1);
        for (int i = 0; i < Layout::Count; ++i)
        {
            if (!plan.size[i].width || i == Layout::History1) continue;
            if (i == Layout::History0)
            {
                // A single history cannot be read and written in one draw.
                // SSR additionally needs the ray distances for reprojection.
                bool ready = true;
                if constexpr (std::is_same_v<Layout, PostFxResource::ReflectionLayout>)
                    ready = work.targets[Layout::Distance].surface != nullptr;
                if (ready && ensure(Layout::History0) && ensure(Layout::History1)) continue;
                work.targets[Layout::History0].Release();
                work.targets[Layout::History1].Release();
                work.historyFrame = 0;
            }
            else if (ensure(i)) continue;
            work.failedAt = PassTargetFailureTime();
            if (plan.Required(i)) return false;
        }
        return work.targets[0].surface != nullptr;
    }

    export bool MatchesSceneGrid(const rage::grcViewport* vp)
    {
        const auto& R = PostFxResources;
        return vp && R.sceneWidth && R.sceneHeight &&
            R.sceneWidth == RenderScale::ToRenderWidth(uint32_t(vp->mWidth)) &&
            R.sceneHeight == RenderScale::ToRenderHeight(uint32_t(vp->mHeight));
    }

    // A chain of fullscreen passes shares one snapshot. BindEffectSamplers
    // applies the declared states (including defaults) to the registers
    // used by each shader, so no blanket sampler setup is needed.
    export template<size_t N>
    class ScreenSpacePass
    {
        SavedSamplerRange<0, kSSRSamplerSlots> samplers;
        SavedShaders shaders;
        SavedFullscreenConstants constants;
        SavedVertexInput input;
        SavedFrameTargets targets;
        AppliedRenderStates<N> renderStates;
        const bool ready;

    public:
        ScreenSpacePass(IDirect3DDevice9* device, const RenderStateValue (&states)[N], DWORD slots = ~0u) :
            samplers(device, slots), shaders(device), constants(device), input(device), targets(device), renderStates(device, states),
            ready(samplers.saved && shaders.saved && constants.saved && input && renderStates &&
                  targets.DetachSecondary() && SUCCEEDED(device->SetFVF(kScreenVertexFVF))) {}

        explicit operator bool() const { return ready; }
        IDirect3DBaseTexture9* OriginalTexture(DWORD slot) const { return samplers.textures[slot]; }
    };

    // Contact shadows and SSGI use the same fullscreen state and effect.
    // Snapshot once, after reading the game's light constants, and restore
    // before deferred lighting. Frames with no screen draws need no snapshot.
    export class ScreenLightingPass
    {
        std::optional<ScreenSpacePass<std::size(kSSRRenderStates)>> state;

    public:
        IDirect3DDevice9* const device;
        PostFxResource::LightingLayout::Pending pending;

        explicit ScreenLightingPass(IDirect3DDevice9* device) : device(device) {}

        bool Begin()
        {
            if (state) return true;
            if (!device) return false;
            if (state.emplace(device, kSSRRenderStates)) return true;
            state.reset();
            return false;
        }
    };

    export void MatrixMultiply(D3DXMATRIX& out, const D3DXMATRIX& a, const D3DXMATRIX& b)
    {
        D3DXMATRIX r;
        for (int i = 0; i < 4; ++i)
            for (int j = 0; j < 4; ++j)
                r.m[i][j] = a.m[i][0] * b.m[0][j] + a.m[i][1] * b.m[1][j]
                          + a.m[i][2] * b.m[2][j] + a.m[i][3] * b.m[3][j];
        out = r;
    }

    // Binds every sampler of the pixel shader of the pass just begun to the texture its effect
    // parameter holds, found through the shader's constant table (sampler X reads X2D in SSR.fx
    // and AO.fx). D3DX left some holding what the game had bound, about four a frame in the SSR
    // passes: a diagnostic pass read a G-buffer texture where it sampled the depth.
    // Which register takes which parameter is read once per effect and shader from the shader's
    // constant table and kept (EffectBindings), as the effects keep their shaders for the whole
    // game; cleared on a lost device. What the registers get is written for every draw, through the
    // game's device wrapper and the device both: SSR coming out empty in play, while it worked in the
    // pause menu, was the wrapper dropping textures it had on record (SetTextureBoth), not this map.

    // The same holds for the float constants: with the ones D3DX left, SSGI's accumulation decoded the right depth
    // (6.1 m) as 15.3 m through fNearPlane and fLogDepthRange while vec2PrevDepthRange, in another register, came through.
    // Each float constant of the shader is written from its parameter, a register per vector or array element.
    export struct EffectConstant
    {
        UINT reg; UINT count; D3DXHANDLE param; std::string name; D3DXREGISTER_SET set;
        // From the parameter's description: a scalar or vector of floats, integers or booleans, and its elements
        bool usable = false;
        D3DXPARAMETER_TYPE type = D3DXPT_FLOAT;
        UINT columns = 0;
        UINT packedBytes = 0;
        std::vector<D3DXHANDLE> elements;
    };

    export struct EffectSampler
    {
        UINT reg; D3DXHANDLE param; std::string name;
        bool setStates = false;     // SSR.fx's samplers below kSSRSamplerSlots, whose states its callers save
        SamplerStates states{};
    };

    export struct EffectBinding
    {
        std::vector<EffectSampler> samplers;
        std::vector<EffectConstant> constants;
        UINT firstFloat = kPSConstCount;
        UINT endFloat = 0;
    };

    export std::map<std::pair<ID3DXEffect*, IDirect3DPixelShader9*>, EffectBinding>& EffectBindings()
    {
        static std::map<std::pair<ID3DXEffect*, IDirect3DPixelShader9*>, EffectBinding> bindings;
        return bindings;
    }

    export std::vector<EffectSampler> FindEffectSamplers(ID3DXEffect* effect, IDirect3DPixelShader9* ps,
                                                         std::vector<EffectConstant>* constants = nullptr)
    {
        std::vector<EffectSampler> samplers;
        std::vector<DWORD> function;
        UINT size = 0;
        if (SUCCEEDED(ps->GetFunction(nullptr, &size)) && size)
        {
            function.resize((size + 3) / 4);
            if (FAILED(ps->GetFunction(function.data(), &size)))
                function.clear();
        }
        // Large address aware, as the game is: without it D3DX takes a handle of a table above 2 GB for the name of a
        // constant and reads it as a string, which crashed in GetConstantDesc
        ID3DXConstantTable* table = nullptr;
        if (function.empty() || FAILED(D3DXGetShaderConstantTableEx(function.data(), D3DXCONSTTABLE_LARGEADDRESSAWARE, &table)) || !table)
            return samplers;

        D3DXCONSTANTTABLE_DESC tableDesc = {};
        table->GetDesc(&tableDesc);
        for (UINT i = 0; i < tableDesc.Constants; ++i)
        {
            D3DXCONSTANT_DESC desc = {};
            UINT count = 1;
            if (FAILED(table->GetConstantDesc(table->GetConstant(nullptr, i), &desc, &count)) || !desc.Name)
                continue;
            if (desc.RegisterSet != D3DXRS_SAMPLER && constants)
            {
                if (D3DXHANDLE param = effect->GetParameterByName(nullptr, desc.Name))
                    constants->push_back({ desc.RegisterIndex, desc.RegisterCount, param, desc.Name, desc.RegisterSet });
                continue;
            }
            if (desc.RegisterSet != D3DXRS_SAMPLER)
                continue;
            if (D3DXHANDLE param = effect->GetParameterByName(nullptr, (std::string(desc.Name) + "2D").c_str()))
                samplers.push_back({ desc.RegisterIndex, param, desc.Name });
        }
        table->Release();
        return samplers;
    }

    bool BindEffectConstants(IDirect3DDevice9* pDevice, ID3DXEffect* effect, const EffectBinding& binding)
    {
        // D3DX has just committed the effect. Compare the real device's
        // float registers in one read and repair only the mismatches.
        auto* real = RealDevice(pDevice);
        std::array<float, kPSConstCount * 4> registers;
        const UINT first = binding.firstFloat;
        const bool snapshot = binding.endFloat > first &&
            SUCCEEDED(real->GetPixelShaderConstantF(first, registers.data() + 4 * first, binding.endFloat - first));
        std::string traced;
        for (const auto& c : binding.constants)
        {
            if (!c.usable)
                continue;
            const UINT elements = UINT(c.elements.size());
            const UINT columns = c.columns;
            // Integers and booleans in their own register sets (loop counters, static branches)
            if (c.set == D3DXRS_INT4 || c.set == D3DXRS_BOOL)
            {
                int values[16 * 4] = {};
                for (UINT e = 0; e < elements; ++e)
                {
                    D3DXHANDLE h = c.elements[e];
                    if (c.type == D3DXPT_FLOAT)
                    {
                        float f[4] = {};
                        if (FAILED(effect->GetFloatArray(h, f, columns))) return false;
                        for (UINT k = 0; k < columns; ++k)
                            values[e * 4 + k] = int(f[k]);
                    }
                    else if (FAILED(c.type == D3DXPT_BOOL ? effect->GetBoolArray(h, &values[e * 4], columns)
                                                        : effect->GetIntArray(h, &values[e * 4], columns)))
                        return false;
                }
                if (c.set == D3DXRS_INT4)
                {
                    const HRESULT hr = pDevice->SetPixelShaderConstantI(c.reg, values, c.count);
                    if (FAILED(real == pDevice ? hr : real->SetPixelShaderConstantI(c.reg, values, c.count))) return false;
                }
                else
                {
                    BOOL b[16] = {};
                    for (UINT e = 0; e < (std::min)(c.count, 16u); ++e)
                        b[e] = values[e * 4] != 0;
                    const HRESULT hr = pDevice->SetPixelShaderConstantB(c.reg, b, c.count);
                    if (FAILED(real == pDevice ? hr : real->SetPixelShaderConstantB(c.reg, b, c.count))) return false;
                }
                continue;
            }
            if (c.set != D3DXRS_FLOAT4)
                continue;
            auto* have = registers.data() + 4 * c.reg;
            if (!snapshot && FAILED(real->GetPixelShaderConstantF(c.reg, have, c.count)))
                return false;
            float want[16 * 4];
            bool differs;
            // A complete float4 array already has the device register layout.
            // Keep the element handles for drivers that reject a bulk read.
            if (c.packedBytes && SUCCEEDED(effect->GetValue(c.param, want, c.packedBytes)))
                differs = !std::equal(want, want + 4 * c.count, have);
            else
            {
                std::memcpy(want, have, c.count * 4 * sizeof(float));
                for (UINT e = 0; e < elements; ++e)
                {
                    D3DXHANDLE h = c.elements[e];
                    if (c.type == D3DXPT_FLOAT)
                    {
                        if (FAILED(effect->GetFloatArray(h, &want[e * 4], columns))) return false;
                    }
                    else
                    {
                        int v[4] = {};
                        if (FAILED(c.type == D3DXPT_BOOL ? effect->GetBoolArray(h, v, columns)
                                                        : effect->GetIntArray(h, v, columns))) return false;
                        for (UINT k = 0; k < columns; ++k)
                            want[e * 4 + k] = float(v[k]);
                    }
                }
                differs = false;
                for (UINT e = 0; e < elements; ++e)
                    for (UINT k = 0; k < columns; ++k)
                        differs |= want[e * 4 + k] != have[e * 4 + k];
            }
            if (differs)
            {
                if (!RageDirect3DDevice9::SetPixelConstantsBoth(pDevice, c.reg, want, c.count)) return false;
                if (SSRTrace::Active())
                {
                    char item[160];
                    snprintf(item, sizeof(item), " c%u %s=%g (was %g)", c.reg, c.name.c_str(), want[0], have[0]);
                    traced += item;
                }
                std::memcpy(have, want, c.count * 4 * sizeof(float));
            }
        }
        if (SSRTrace::Active() && !traced.empty())
            SSRTrace::Line("  constants set:%s", traced.c_str());
        return true;
    }

    // The registers of a shader of an effect and the parameters they take, read once
    export const EffectBinding& GetEffectBinding(ID3DXEffect* effect, IDirect3DPixelShader9* ps)
    {
        auto& bindings = EffectBindings();
        const auto key = std::make_pair(effect, ps);
        if (auto it = bindings.find(key); it != bindings.end())
            return it->second;

        EffectBinding binding;
        binding.samplers = FindEffectSamplers(effect, ps, &binding.constants);
        for (auto& c : binding.constants)
        {
            D3DXPARAMETER_DESC pd = {};
            c.usable = SUCCEEDED(effect->GetParameterDesc(c.param, &pd)) &&
                (pd.Type == D3DXPT_FLOAT || pd.Type == D3DXPT_INT || pd.Type == D3DXPT_BOOL) &&
                (pd.Class == D3DXPC_SCALAR || pd.Class == D3DXPC_VECTOR) && c.count > 0 && c.count <= 16;
            if (!c.usable)
                continue;
            if (c.set == D3DXRS_FLOAT4)
            {
                if (c.reg > kPSConstCount - c.count)
                {
                    c.usable = false;
                    continue;
                }
                binding.firstFloat = (std::min)(binding.firstFloat, c.reg);
                binding.endFloat = (std::max)(binding.endFloat, c.reg + c.count);
            }
            c.type = pd.Type;
            c.columns = (std::min)(pd.Columns, 4u);
            if (c.set == D3DXRS_FLOAT4 && pd.Type == D3DXPT_FLOAT && pd.Class == D3DXPC_VECTOR &&
                pd.Columns == 4 && pd.Elements == c.count && c.count > 1 && pd.Bytes == c.count * 4 * sizeof(float))
                c.packedBytes = pd.Bytes;
            const UINT elements = pd.Elements ? (std::min)(pd.Elements, c.count) : 1;
            for (UINT e = 0; e < elements; ++e)
                c.elements.push_back(pd.Elements ? effect->GetParameterElement(c.param, e) : c.param);
        }
        if (effect == PostFxResources.SSREffect)
        {
            for (auto& sampler : binding.samplers)
            {
                if (sampler.reg >= kSSRSamplerSlots)
                    continue;
                auto found = SSRSamplerStates.find(sampler.name);
                sampler.setStates = true;
                sampler.states = found != SSRSamplerStates.end() ? found->second
                    : SamplerStates{ D3DTEXF_POINT, D3DTEXF_POINT, D3DTEXF_NONE, D3DTADDRESS_CLAMP, D3DTADDRESS_CLAMP };
            }
        }
        // A shader whose table could not be read is tried again next time
        if (binding.samplers.empty() && binding.constants.empty())
        {
            static EffectBinding none;
            return none;
        }
        return bindings.emplace(key, std::move(binding)).first->second;
    }

    // These passes bind their textures directly on fixed sampler slots.
    export bool BindEffectConstantsOnly(IDirect3DDevice9* pDevice, ID3DXEffect* effect)
    {
        IDirect3DPixelShader9* ps = nullptr;
        if (FAILED(RealDevice(pDevice)->GetPixelShader(&ps)) || !ps)
            return false;
        const auto& binding = GetEffectBinding(effect, ps);
        ps->Release();
        return BindEffectConstants(pDevice, effect, binding);
    }

    export struct FixedSampler
    {
        IDirect3DBaseTexture9* texture;
        D3DTEXTUREFILTERTYPE filter = D3DTEXF_POINT;
        D3DTEXTUREADDRESS address = D3DTADDRESS_CLAMP;
        D3DTEXTUREFILTERTYPE mip = D3DTEXF_NONE;
    };

    // For pixel-only effects with consecutive sampler registers. The caller saves
    // device state once per chain and binds the render targets and viewport.
    export template<DWORD First = 0, size_t N>
    bool DrawFixedSamplerPass(IDirect3DDevice9* device, ID3DXEffect* effect, D3DXHANDLE technique,
                              const FixedSampler (&inputs)[N], const ScreenQuad& quad)
    {
        static_assert(First + N <= 16);
        UINT passes = 0;
        if (!technique || FAILED(effect->SetTechnique(technique)) ||
            FAILED(effect->Begin(&passes, D3DXFX_DONOTSAVESTATE))) return false;
        bool ok = passes && SUCCEEDED(effect->BeginPass(0));
        if (ok)
        {
            ok = SUCCEEDED(effect->CommitChanges());
            for (DWORD i = 0; i < N && ok; ++i)
            {
                const auto& input = inputs[i];
                const DWORD slot = First + i;
                ok = BindDataSampler(device, slot, input.texture, input.filter, input.address, input.mip);
            }
            ok = ok && BindEffectConstantsOnly(device, effect) && SUCCEEDED(quad.Draw(device));
            if (FAILED(effect->EndPass())) ok = false;
        }
        return SUCCEEDED(effect->End()) && ok;
    }

    export bool BindEffectSamplers(IDirect3DDevice9* pDevice, ID3DXEffect* effect)
    {
        IDirect3DPixelShader9* ps = nullptr;
        if (FAILED(RealDevice(pDevice)->GetPixelShader(&ps)) || !ps)
            return false;
        const auto& binding = GetEffectBinding(effect, ps);
        const auto& samplers = binding.samplers;
        // Keep D3DX's own bindings if the runtime omitted the constant
        // table. GetEffectBinding retries missing metadata on the next draw.
        if (samplers.empty() && SSRTrace::Active())
            SSRTrace::Line("  no sampler metadata, using D3DX bindings");
        const void* shader = ps;
        ps->Release();
        if (!BindEffectConstants(pDevice, effect, binding)) return false;

        std::string traced;
        for (const auto& sampler : samplers)
        {
            const UINT reg = sampler.reg;
            const D3DXHANDLE param = sampler.param;
            if (sampler.setStates)
            {
                const SamplerStates& st = sampler.states;
                if (!SetSamplerStateBoth(pDevice, reg, D3DSAMP_MINFILTER, st[0]) ||
                    !SetSamplerStateBoth(pDevice, reg, D3DSAMP_MAGFILTER, st[1]) ||
                    !SetSamplerStateBoth(pDevice, reg, D3DSAMP_MIPFILTER, st[2]) ||
                    !SetSamplerStateBoth(pDevice, reg, D3DSAMP_ADDRESSU, st[3]) ||
                    !SetSamplerStateBoth(pDevice, reg, D3DSAMP_ADDRESSV, st[4]) ||
                    !SetSamplerStateBoth(pDevice, reg, D3DSAMP_SRGBTEXTURE, FALSE)) return false;
            }
            else if (effect == PostFxResources.AOEffect && !SetSamplerStateBoth(pDevice, reg, D3DSAMP_SRGBTEXTURE, FALSE))
                return false;
            IDirect3DBaseTexture9* want = nullptr;
            IDirect3DBaseTexture9* have = nullptr;
            if (FAILED(effect->GetTexture(param, &want))) return false;
            if (SSRTrace::Active())
                RealDevice(pDevice)->GetTexture(reg, &have);
            // Always, through both: the wrapper may hold want on record while the device has another
            if (!SetTextureBoth(pDevice, reg, want))
            {
                SAFE_RELEASE(want);
                SAFE_RELEASE(have);
                return false;
            }
            if (SSRTrace::Active())
            {
                D3DXPARAMETER_DESC desc = {};
                effect->GetParameterDesc(param, &desc);
                DWORD minFilter = 0, srgb = 0;
                RealDevice(pDevice)->GetSamplerState(reg, D3DSAMP_MINFILTER, &minFilter);
                RealDevice(pDevice)->GetSamplerState(reg, D3DSAMP_SRGBTEXTURE, &srgb);
                traced += " s" + std::to_string(reg) + "=" + (desc.Name ? desc.Name : "?") + ":" + SSRTrace::TextureName(want) +
                    (want != have ? "(was " + SSRTrace::TextureName(have) + ")" : "") + (minFilter == D3DTEXF_LINEAR ? "/lin" : "/pt") + (srgb ? "/SRGB" : "");
            }
            SAFE_RELEASE(want);
            SAFE_RELEASE(have);
        }
        if (SSRTrace::Active())
            SSRTrace::Line("  bind ps %p, %u samplers:%s", shader, unsigned(samplers.size()), traced.c_str());
        return true;
    }

    // Where the passes of SSR.fx read their noise this frame: moved on every frame while they accumulate, so the
    // accumulation averages it out, else the same every frame.
    export bool SetNoiseOffset(ID3DXEffect* effect, bool accumulating)
    {
        auto offset = accumulating ? FrameHistory::NoiseOffset() : std::array<float, 2>{};
        return SUCCEEDED(effect->SetFloatArray(PostFxResources.SSREffectHandles.vec2NoiseOffset, offset.data(), 2));
    }

    // The accumulation passes of SSR.fx follow temporal AA's motion vectors, when it drew them this frame and there is
    // a history to take from them (see TemporalHistoryUV), else the camera alone.
    template <typename Handles>
    bool BindMotionVectors(ID3DXEffect* effect, const Handles& h, bool history)
    {
        auto motion = history ? FrameHistory::MotionVectors() : nullptr;
        // A failed parameter update can leave the preceding frame bound.
        // Fall back to the camera unless both motion inputs are current.
        bool ready = SUCCEEDED(effect->SetTexture(h.MotionTex2D, motion)) && motion;
        if (ready)
        {
            const auto jitter = FrameHistory::JitterDeltaUV();
            const auto& R = PostFxResources;
            const D3DXVECTOR4 reprojection(jitter[0], jitter[1], float(R.sceneWidth), float(R.sceneHeight));
            ready = SUCCEEDED(effect->SetVector(h.vec4MotionReprojection, &reprojection));
        }
        return SUCCEEDED(effect->SetFloat(h.fUseMotion, ready ? 1.0f : 0.0f));
    }

    // The camera parameters the screen space effects share, under the same names in each effect.

    // View space from depth for a width x height target: the scale and offset that turn a pixel
    // into its view ray.
    export D3DXVECTOR4 ProjInfo(const D3DMATRIX& proj, float width, float height)
    {
        return D3DXVECTOR4(-2.0f / (width * proj._11), -2.0f / (height * proj._22),
                           (1.0f - proj._31) / proj._11, (1.0f + proj._32) / proj._22);
    }

    // Convert the perspective projection once on the CPU. Marching and
    // reconstruction must agree on the source depth grid at every pass size.
    export D3DMATRIX TextureProjection(D3DMATRIX projection)
    {
        const auto& R = PostFxResources;
        const GtaIV::D3D9Raster raster(int(R.sceneWidth), int(R.sceneHeight));
        raster.Project(projection._31, projection._32, projection._34);
        return projection;
    }

    // vec2InvViewportSize and vec4ProjInfo: pixel size and reconstruction basis for a width x
    // height target.
    export template <typename Handles>
    bool SetTargetSize(ID3DXEffect* effect, const Handles& h, const D3DMATRIX& proj, float width, float height)
    {
        const float invViewportSize[] = { 1.0f / width, 1.0f / height };
        const HRESULT size = effect->SetFloatArray(h.vec2InvViewportSize, invViewportSize, 2);
        const auto projInfo = ProjInfo(TextureProjection(proj), width, height);
        const HRESULT projection = effect->SetVector(h.vec4ProjInfo, &projInfo);
        return SUCCEEDED(size) && SUCCEEDED(projection);
    }

    // The full-size smoothing radius is measured in scene pixels.
    // Older effects still use the general kernel at every pass size.
    export D3DXHANDLE BindSurfaceDenoise(ID3DXEffect* effect, bool halfSize, float reflectionMode,
                                        IDirect3DTexture9* depth)
    {
        const auto& R = PostFxResources;
        const auto& h = R.SSREffectHandles;
        const float radius = halfSize ? R.fSSRDenoiseRadius * 0.5f : R.fSSRDenoiseRadius;
        if (FAILED(effect->SetFloat(h.fDenoiseSSROnly, reflectionMode))) return nullptr;
        // The fallback G-buffer depth can outlive a render-scale change.
        // Merge depth taps only on a matching full-resolution grid.
        if (!halfSize && depth)
        {
            const auto full = radius == 1.f ? h.techSSRDenoiseFullUnit :
                              radius == 2.f ? h.techSSRDenoiseFullTwo : nullptr;
            D3DSURFACE_DESC desc{};
            if (full && SUCCEEDED(depth->GetLevelDesc(0, &desc)) &&
                desc.Width == R.sceneWidth && desc.Height == R.sceneHeight) return full;
        }
        if (radius == 1.0f && h.techSSRDenoiseUnit) return h.techSSRDenoiseUnit;
        if (FAILED(effect->SetFloat(h.fDenoiseRadius, radius))) return nullptr;
        return h.techSSRDenoise;
    }

    // fNearPlane and fLogDepthRange, for linear depth from the depth buffer.
    export template <typename Handles>
    bool SetDepthRange(ID3DXEffect* effect, const Handles& h, float nearClip, float farClip)
    {
        const HRESULT nearResult = effect->SetFloat(h.fNearPlane, nearClip);
        const HRESULT range = effect->SetFloat(h.fLogDepthRange, FrameHistory::LogDepthRange(nearClip, farClip));
        return SUCCEEDED(nearResult) && SUCCEEDED(range);
    }

    // The fog pass replaces this depth partway through the frame. Only
    // use a copy that belongs to the camera used for history coordinates.
    template <typename Handles>
    bool BindHistoryDepth(ID3DXEffect* effect, const Handles& h, bool current)
    {
        const auto& R = PostFxResources;
        const auto& camera = current ? FrameHistory::Current() : FrameHistory::Previous();
        const bool valid = camera.Valid && R.nPreAlphaDepthFrame && R.nPreAlphaDepthFrame == camera.Frame;
        auto* depth = valid && R.PreAlphaDepthCopyRT ? R.PreAlphaDepthCopyRT->mD3DTexture : nullptr;
        const float range[] = { camera.Near, camera.LogDepthRange };
        const bool ready = SUCCEEDED(effect->SetTexture(h.PrevDepthTex2D, depth)) && depth &&
                           SUCCEEDED(effect->SetFloatArray(h.vec2PrevDepthRange, range, 2));
        return SUCCEEDED(effect->SetFloat(h.fUsePrevDepth, ready ? 1.0f : 0.0f));
    }

    // Missing textures can use the camera fallback. A failed selector
    // could instead read a stale texture, so reject that history draw.
    export template <typename Handles>
    bool BindReprojection(ID3DXEffect* effect, const Handles& h, const D3DXVECTOR4 (&rows)[4], bool current = false)
    {
        return SUCCEEDED(effect->SetVectorArray(h.vec4ViewToPrevClip, rows, 4)) &&
               BindHistoryDepth(effect, h, current) && BindMotionVectors(effect, h, !current);
    }

    // World to reconstruction space rotation rows: the view's axes with x (and z, when _34 is
    // negative) flipped, as ViewToClipRows below.
    export void WorldToViewRows(const rage::grcViewport* vp, D3DXVECTOR4 rows[3])
    {
        const auto& viewInv = *(const D3DXMATRIX*)vp->mViewInverseMatrix;
        const float axisSign[3] = { -1.0f, 1.0f, (((const D3DMATRIX*)vp->mProjectionMatrix)->_34 < 0.0f) ? -1.0f : 1.0f };
        for (int row = 0; row < 3; ++row)
            rows[row] = D3DXVECTOR4(viewInv.m[row][0] * axisSign[row], viewInv.m[row][1] * axisSign[row],
                                    viewInv.m[row][2] * axisSign[row], 0.0f);
    }

    // Both marches use these effect parameters. The paired path always
    // uses the same half-size grid and temporal noise for both effects.
    export bool BindLightingMarch(const rage::grcViewport* vp, IDirect3DTexture9* depth, float width, float height,
                                  bool temporal, D3DXVECTOR4 (&toView)[3])
    {
        const auto& R = PostFxResources;
        const auto& h = R.SSREffectHandles;
        auto* effect = R.SSREffect;
        const auto& proj = *(const D3DMATRIX*)vp->mProjectionMatrix;
        WorldToViewRows(vp, toView);
        auto* normal = R.mNormalRT ? R.mNormalRT->mD3DTexture : nullptr;
        auto* specular = R.mSpecularRT ? R.mSpecularRT->mD3DTexture : nullptr;
        return SetTargetSize(effect, h, proj, width, height) &&
               SetDepthRange(effect, h, vp->mNearClip, vp->mFarClip) &&
               SetNoiseOffset(effect, temporal) &&
               SUCCEEDED(effect->SetTexture(h.DepthTex2D, depth)) &&
               SUCCEEDED(effect->SetTexture(h.NormalTex2D, normal)) &&
               SUCCEEDED(effect->SetTexture(h.SpecularTex2D, specular)) &&
               SUCCEEDED(effect->SetFloat(h.fUseGBufferNormals, normal && R.bSSRGBufferNormals ? 1.f : 0.f)) &&
               SUCCEEDED(effect->SetVectorArray(h.vec4WaterToView, toView, 3));
    }

    // SSR.fx reconstructs with reversed X (and Z for a right-handed view).
    // Project into the texture that actually supplies the history. Water
    // can already be reading this frame, in which case view cancels out.
    export void ViewToClipRows(const rage::grcViewport* vp, D3DXVECTOR4 rows[4], bool current = false)
    {
        const auto& previous = FrameHistory::Previous();
        const auto& projection = *(const D3DXMATRIX*)vp->mProjectionMatrix;
        const bool sameView = current || !previous.Valid;
        const GtaIV::D3D9Raster raster(
            sameView ? int(PostFxResources.sceneWidth) : previous.Width,
            sameView ? int(PostFxResources.sceneHeight) : previous.Height);
        D3DXMATRIX m;
        if (sameView) m = projection;
        else MatrixMultiply(m, *(const D3DXMATRIX*)vp->mViewInverseMatrix, previous.ViewProjection);
        const float axisSign[4] = { -1.0f, 1.0f, projection._34 < 0.0f ? -1.0f : 1.0f, 1.0f };
        for (int row = 0; row < 4; ++row)
        {
            const float s = axisSign[row];
            rows[row] = D3DXVECTOR4(m.m[row][0] * s, m.m[row][1] * s, m.m[row][2] * s, m.m[row][3] * s);
            raster.Project(rows[row].x, rows[row].y, rows[row].w);
        }
    }

    // The depth the passes of the lighting phase read: the copy from the end of this frame's G-buffer pass, or
    // _DEFERRED_GBUFFER_3_ where there is none.
    export IDirect3DTexture9* LightingDepth()
    {
        auto& R = PostFxResources;
        if (R.SceneDepthTex && R.SceneDepthTex->mD3DTexture && R.nSceneDepthFrame && R.nSceneDepthFrame == FrameHistory::Frame())
            return R.SceneDepthTex->mD3DTexture;
        return R.mDepthRT ? R.mDepthRT->mD3DTexture : nullptr;
    }

    // A second output must be writable and the previous target restored even
    // when the effect fails to start. An empty MRT slot returns NOTFOUND.
    export class SecondTarget
    {
    public:
        SecondTarget(IDirect3DDevice9* device, IDirect3DSurface9* target) : device(device)
        {
            if (!target) return;
            const HRESULT hr = device->GetRenderTarget(1, &previous);
            if ((FAILED(hr) && hr != D3DERR_NOTFOUND) ||
                FAILED(device->GetRenderState(D3DRS_COLORWRITEENABLE1, &writes)) ||
                FAILED(device->SetRenderTarget(1, target)))
                return;
            bound = true;
            ready = SUCCEEDED(device->SetRenderState(D3DRS_COLORWRITEENABLE1, 0xF));
        }

        ~SecondTarget()
        {
            if (bound)
            {
                device->SetRenderTarget(1, previous);
                device->SetRenderState(D3DRS_COLORWRITEENABLE1, writes);
            }
            SAFE_RELEASE(previous);
        }

        explicit operator bool() const { return ready; }
        SecondTarget(const SecondTarget&) = delete;
        SecondTarget& operator=(const SecondTarget&) = delete;

    private:
        IDirect3DDevice9* device;
        IDirect3DSurface9* previous = nullptr;
        DWORD writes = 0;
        bool bound = false;
        bool ready = false;
    };

    // Mip chains and bilateral filters can submit several quads per pass.
    export bool DrawEffectQuad(IDirect3DDevice9* device, ID3DXEffect* effect, const ScreenQuad& quad, int profile = -1)
    {
        if (FAILED(effect->CommitChanges()) || !BindEffectSamplers(device, effect)) return false;
        if (SSRTrace::Active()) SSRTrace::State(device, "effect pass");
        ProfilerScope timed(device, profile);
        return SUCCEEDED(quad.Draw(device));
    }

    // The caller owns Begin/End and saves the device state once per chain.
    export bool DrawBoundEffectPass(IDirect3DDevice9* device, ID3DXEffect* effect, UINT pass,
                                    const ScreenQuad& quad, int profile = -1)
    {
        if (FAILED(effect->BeginPass(pass))) return false;
        const bool drawn = DrawEffectQuad(device, effect, quad, profile);
        const HRESULT end = effect->EndPass();
        return drawn && SUCCEEDED(end);
    }

    // Change the primary grid before binding the second output. The previous
    // pass may have been at a different resolution (notably before upsampling).
    export bool DrawEffectPass(IDirect3DDevice9* pDevice, ID3DXEffect* effect, D3DXHANDLE technique, IDirect3DSurface9* target,
                               float width, float height, int profile = -1, IDirect3DSurface9* secondary = nullptr)
    {
        if (!target || !technique || FAILED(pDevice->SetRenderTarget(0, target))) return false;
        SecondTarget second(pDevice, secondary);
        UINT passes = 0;
        if ((secondary && !second) || FAILED(effect->SetTechnique(technique)) || FAILED(effect->Begin(&passes, D3DXFX_DONOTSAVESTATE)))
            return false;
        if (SSRTrace::Active())
        {
            // The viewport the device holds against the target's size and the quad's: a quad or viewport of another
            // size than the target draws part of it, and the passes rebuild positions on the wrong grid.
            D3DXTECHNIQUE_DESC tech = {};
            effect->GetTechniqueDesc(technique, &tech);
            D3DSURFACE_DESC desc = {};
            if (target)
                target->GetDesc(&desc);
            D3DVIEWPORT9 view = {};
            pDevice->GetViewport(&view);
            SSRTrace::Line("  draw %s: target %ux%u, viewport %ux%u at %u,%u, quad %.0fx%.0f", tech.Name ? tech.Name : "?",
                desc.Width, desc.Height, unsigned(view.Width), unsigned(view.Height), unsigned(view.X), unsigned(view.Y), width, height);
        }
        const bool drawn = passes && DrawBoundEffectPass(pDevice, effect, 0, ScreenQuad::Full(width, height), profile);
        const HRESULT end = effect->End();
        return drawn && SUCCEEDED(end);
    }
}
