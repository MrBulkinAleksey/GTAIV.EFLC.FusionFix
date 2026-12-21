module;

#include <common.hxx>
#include <array>
#include <utility>

export module postfxstate;

import common;
import comvars;
import screenquad;

#ifndef SAFE_RELEASE
#define SAFE_RELEASE(p) { if (p) { (p)->Release(); (p)=NULL; } }
#endif

// Shared by the scene effects and the final output passes. No dependency
// on the frame generator or any effect that uses these guards.
namespace PostFxPass
{
    using RageDirect3DDevice9::RealDevice;
    using RageDirect3DDevice9::SetTextureBoth;
    using RageDirect3DDevice9::SetSamplerStateBoth;

    // SSR distance is point sampled. Contact shadows also need filtering.
    // Both can share an MRT draw with an RGBA16F colour target.
    export bool SupportsScalarMrt(IDirect3DDevice9* device, bool filtered)
    {
        auto* real = RealDevice(device);
        D3DCAPS9 caps{};
        D3DDEVICE_CREATION_PARAMETERS cp{};
        IDirect3D9* d3d = nullptr;
        if (FAILED(real->GetDeviceCaps(&caps)) || caps.NumSimultaneousRTs < 2 ||
            !(caps.PrimitiveMiscCaps & D3DPMISCCAPS_MRTINDEPENDENTBITDEPTHS) ||
            FAILED(real->GetCreationParameters(&cp)) || FAILED(real->GetDirect3D(&d3d)) || !d3d)
            return false;
        D3DDISPLAYMODE mode{};
        const bool supported = SUCCEEDED(d3d->GetAdapterDisplayMode(cp.AdapterOrdinal, &mode)) &&
            SUCCEEDED(d3d->CheckDeviceFormat(cp.AdapterOrdinal, cp.DeviceType, mode.Format,
                D3DUSAGE_RENDERTARGET | (filtered ? D3DUSAGE_QUERY_FILTER : 0u), D3DRTYPE_TEXTURE, D3DFMT_R16F));
        d3d->Release();
        return supported;
    }

    // Private render textures stay outside the game's streaming budget.
    // Publish the texture and its render surface together.
    export bool CreatePassTarget(IDirect3DDevice9* device, UINT width, UINT height,
        IDirect3DTexture9*& texture, IDirect3DSurface9*& surface, D3DFORMAT format = D3DFMT_A16B16G16R16F, UINT levels = 1)
    {
        IDirect3DTexture9* created = nullptr;
        if (!device || FAILED(RealDevice(device)->CreateTexture(width, height, levels, D3DUSAGE_RENDERTARGET,
            format, D3DPOOL_DEFAULT, &created, nullptr)) || !created)
            return false;
        IDirect3DSurface9* level = nullptr;
        if (FAILED(created->GetSurfaceLevel(0, &level)) || !level)
        {
            created->Release();
            return false;
        }
        texture = created;
        surface = level;
        return true;
    }

    export bool PassTargetCoolingDown(DWORD failedAt)
    {
        return failedAt && GetTickCount() - failedAt < 2000u;
    }

    // Zero denotes a complete set, including when GetTickCount wraps.
    export DWORD PassTargetFailureTime()
    {
        const DWORD now = GetTickCount();
        return now ? now : MAXDWORD;
    }

    // Full-size staging and presentation copies may also resolve an MSAA
    // back buffer. Retry only a rejected filter, never a lost device.
    export bool CopySurface(IDirect3DDevice9* device, IDirect3DSurface9* source, IDirect3DSurface9* destination)
    {
        if (!device || !source || !destination) return false;
        const HRESULT hr = device->StretchRect(source, nullptr, destination, nullptr, D3DTEXF_NONE);
        return SUCCEEDED(hr) || (hr == D3DERR_INVALIDCALL &&
            SUCCEEDED(device->StretchRect(source, nullptr, destination, nullptr, D3DTEXF_POINT)));
    }

    // Owned by the render thread. Release explicitly before a D3D9
    // reset and only after retiring any outstanding bridge copies.
    export struct ColorTarget
    {
        IDirect3DTexture9* texture = nullptr;
        IDirect3DSurface9* surface = nullptr;

        ColorTarget() = default;
        ColorTarget(const ColorTarget&) = delete;
        ColorTarget& operator=(const ColorTarget&) = delete;
        explicit operator bool() const { return texture != nullptr; }

        bool Create(IDirect3DDevice9* device, UINT width, UINT height, D3DFORMAT format)
        {
            if (texture || !CreatePassTarget(device, width, height, texture, surface, format)) return false;
            targetWidth = width;
            targetHeight = height;
            targetFormat = format;
            return true;
        }

        bool Matches(UINT width, UINT height, D3DFORMAT format) const
        {
            return texture && targetWidth == width && targetHeight == height && targetFormat == format;
        }

        // Exchange roles without releasing either allocation. Bridge copies
        // are tracked by texture identity, independent of the current role.
        void Swap(ColorTarget& other)
        {
            std::swap(texture, other.texture);
            std::swap(surface, other.surface);
            std::swap(targetWidth, other.targetWidth);
            std::swap(targetHeight, other.targetHeight);
            std::swap(targetFormat, other.targetFormat);
            std::swap(failedAt, other.failedAt);
        }

        // Only for render-thread scratch targets without outstanding bridge copies.
        bool Ensure(IDirect3DDevice9* device, UINT width, UINT height, D3DFORMAT format)
        {
            if (Matches(width, height, format)) return true;
            if (PassTargetCoolingDown(failedAt)) return false;
            Release();
            if (Create(device, width, height, format)) return true;
            failedAt = PassTargetFailureTime();
            return false;
        }

        bool CopyFrom(IDirect3DDevice9* device, IDirect3DSurface9* source, const D3DSURFACE_DESC& desc)
        {
            return source && Ensure(device, desc.Width, desc.Height, desc.Format) &&
                CopySurface(device, source, surface);
        }

        bool Release()
        {
            failedAt = 0;
            if (!texture) return false;
            SAFE_RELEASE(surface);
            SAFE_RELEASE(texture);
            return true;
        }

    private:
        DWORD failedAt = 0;
        UINT targetWidth = 0, targetHeight = 0;
        D3DFORMAT targetFormat = D3DFMT_UNKNOWN;
    };

    export struct RenderStateValue { D3DRENDERSTATETYPE state; DWORD value; };
    export struct SamplerStateValue { D3DSAMPLERSTATETYPE state; DWORD value; };

    export constexpr RenderStateValue kSSRRenderStates[] =
    {
        { D3DRS_ZENABLE,          FALSE },
        { D3DRS_ZWRITEENABLE,     FALSE },
        { D3DRS_ALPHABLENDENABLE, FALSE },
        { D3DRS_ALPHATESTENABLE,  FALSE },
        { D3DRS_STENCILENABLE,    FALSE },
        { D3DRS_FOGENABLE,        FALSE },
        { D3DRS_CLIPPING,         FALSE },
        { D3DRS_SCISSORTESTENABLE, FALSE },
        { D3DRS_CLIPPLANEENABLE,  0 },
        { D3DRS_FILLMODE,         D3DFILL_SOLID },
        { D3DRS_SRGBWRITEENABLE,  FALSE },
        { D3DRS_SEPARATEALPHABLENDENABLE, FALSE },
        { D3DRS_CULLMODE,         D3DCULL_NONE },
        { D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE | D3DCOLORWRITEENABLE_ALPHA },
    };

    export constexpr RenderStateValue kAdditiveRGBStates[] =
    {
        { D3DRS_ZENABLE, FALSE }, { D3DRS_ZWRITEENABLE, FALSE }, { D3DRS_ALPHATESTENABLE, FALSE }, { D3DRS_STENCILENABLE, FALSE },
        { D3DRS_CULLMODE, D3DCULL_NONE }, { D3DRS_COLORWRITEENABLE, 0x07 }, { D3DRS_SCISSORTESTENABLE, FALSE },
        { D3DRS_SRGBWRITEENABLE, FALSE }, { D3DRS_FILLMODE, D3DFILL_SOLID }, { D3DRS_CLIPPLANEENABLE, 0 }, { D3DRS_FOGENABLE, FALSE },
        { D3DRS_ALPHABLENDENABLE, TRUE }, { D3DRS_SEPARATEALPHABLENDENABLE, FALSE }, { D3DRS_BLENDOP, D3DBLENDOP_ADD },
        { D3DRS_SRCBLEND, D3DBLEND_ONE }, { D3DRS_DESTBLEND, D3DBLEND_ONE },
    };

    export constexpr SamplerStateValue kSSRSamplerStates[] =
    {
        { D3DSAMP_ADDRESSU,  D3DTADDRESS_CLAMP },
        { D3DSAMP_ADDRESSV,  D3DTADDRESS_CLAMP },
        { D3DSAMP_MAGFILTER, D3DTEXF_POINT },
        { D3DSAMP_MINFILTER, D3DTEXF_POINT },
        { D3DSAMP_MIPFILTER, D3DTEXF_NONE },
        // Depths, normals and light: never sRGB, whatever the game's last draw left on the register
        { D3DSAMP_SRGBTEXTURE, FALSE },
    };
    export constexpr DWORD kSSRSamplerSlots = 11;

    // These passes read linear light or numeric data. Keep the wrapper and
    // runtime in agreement even after another pass changed the device directly.
    export bool SetDataSamplerStates(IDirect3DDevice9* device, DWORD slot, D3DTEXTUREFILTERTYPE filter,
        D3DTEXTUREADDRESS address = D3DTADDRESS_CLAMP, D3DTEXTUREFILTERTYPE mip = D3DTEXF_NONE)
    {
        return SetSamplerStateBoth(device, slot, D3DSAMP_ADDRESSU, address) &&
            SetSamplerStateBoth(device, slot, D3DSAMP_ADDRESSV, address) &&
            SetSamplerStateBoth(device, slot, D3DSAMP_MINFILTER, filter) &&
            SetSamplerStateBoth(device, slot, D3DSAMP_MAGFILTER, filter) &&
            SetSamplerStateBoth(device, slot, D3DSAMP_MIPFILTER, mip) &&
            SetSamplerStateBoth(device, slot, D3DSAMP_SRGBTEXTURE, FALSE);
    }

    export bool BindDataSampler(IDirect3DDevice9* device, DWORD slot, IDirect3DBaseTexture9* texture,
        D3DTEXTUREFILTERTYPE filter, D3DTEXTUREADDRESS address = D3DTADDRESS_CLAMP, D3DTEXTUREFILTERTYPE mip = D3DTEXF_NONE)
    {
        return SetTextureBoth(device, slot, texture) && SetDataSamplerStates(device, slot, filter, address, mip);
    }

    // Snapshot only the samplers a pass reads. D3DX may change their
    // state, so restore the runtime values through both device interfaces.
    export template<DWORD First, DWORD Count>
    struct SavedSamplerRange
    {
        IDirect3DDevice9* device;
        static constexpr bool vertex = First >= D3DVERTEXTEXTURESAMPLER0;
        static constexpr DWORD firstSlot = vertex ? First - D3DVERTEXTEXTURESAMPLER0 : First;
        static_assert(firstSlot + Count <= (vertex ? 4 : 16));
        IDirect3DBaseTexture9* textures[Count]{};
        DWORD states[Count][std::size(kSSRSamplerStates)]{};
        bool saved = true;

        // Masks use slot numbers within the shader stage. Only volume textures need W.
        const DWORD slots;
        const DWORD volumeSlots;
        DWORD addressW[Count]{};
        DWORD boundSlots = 0;
        DWORD unchanged[Count]{};

        explicit SavedSamplerRange(IDirect3DDevice9* pDevice, DWORD mask = ~0u, DWORD volumes = 0)
            : device(pDevice), slots(mask), volumeSlots(volumes)
        {
            auto* real = RealDevice(device);
            for (DWORD i = 0; i < Count; ++i)
            {
                const DWORD bit = 1u << (firstSlot + i);
                if (!(slots & bit)) continue;
                if (FAILED(real->GetTexture(First + i, &textures[i]))) saved = false;
                if ((volumeSlots & bit) && FAILED(real->GetSamplerState(First + i, D3DSAMP_ADDRESSW, &addressW[i]))) saved = false;
                for (size_t j = 0; j < std::size(kSSRSamplerStates); ++j)
                    if (FAILED(real->GetSamplerState(First + i, kSSRSamplerStates[j].state, &states[i][j]))) saved = false;
            }
        }

        // For direct draws that own these slots until Restore. Always bind textures:
        // a render target switch can unbind one after the snapshot. Only the first
        // bind per slot can compare sampler states against the original snapshot.
        bool BindForDraw(DWORD slot, IDirect3DBaseTexture9* texture, D3DTEXTUREFILTERTYPE filter)
        {
            if (!saved || slot - First >= Count) return false;
            const DWORD i = slot - First;
            const DWORD bit = 1u << (firstSlot + i);
            if (!(slots & bit)) return false;
            const bool firstBind = !(boundSlots & bit);
            boundSlots |= bit;
            if (!firstBind || device != RageDirect3DDevice9::GetRuntimeDevice())
            {
                unchanged[i] = 0;
                return BindDataSampler(device, slot, texture, filter);
            }
            if (FAILED(device->SetTexture(slot, texture))) return false;
            for (size_t j = 0; j < std::size(kSSRSamplerStates); ++j)
            {
                const auto [state, value] = kSSRSamplerStates[j];
                const DWORD desired = (state == D3DSAMP_MINFILTER || state == D3DSAMP_MAGFILTER) ? DWORD(filter) : value;
                if (states[i][j] == desired)
                    unchanged[i] |= 1u << j;
                else if (FAILED(device->SetSamplerState(slot, state, desired)))
                    return false;
            }
            return true;
        }

        // Some hooks resume a game draw before the saved texture references can be released.
        bool Restore()
        {
            if (!saved) return false;
            saved = false;
            bool ok = true;
            for (DWORD i = 0; i < Count; ++i)
            {
                const DWORD bit = 1u << (firstSlot + i);
                if (!(slots & bit)) continue;
                if (volumeSlots & bit) ok &= SetSamplerStateBoth(device, First + i, D3DSAMP_ADDRESSW, addressW[i]);
                for (size_t j = 0; j < std::size(kSSRSamplerStates); ++j)
                    if (!(unchanged[i] & (1u << j)))
                        ok &= SetSamplerStateBoth(device, First + i, kSSRSamplerStates[j].state, states[i][j]);
                ok &= SetTextureBoth(device, First + i, textures[i]);
            }
            return ok;
        }

        ~SavedSamplerRange()
        {
            if (saved) Restore();
            for (auto& texture : textures) SAFE_RELEASE(texture);
        }

        SavedSamplerRange(const SavedSamplerRange&) = delete;
        SavedSamplerRange& operator=(const SavedSamplerRange&) = delete;
    };

    // For effects begun with D3DXFX_DONOTSAVESTATE. D3DX's own state saving goes through state blocks on the game's
    // device wrapper, which drops a restore it takes for no change while the device behind it holds another value (see
    // SetTextureBoth): textures and shaders an effect had set stayed on the device. These take what the device itself
    // holds and put it back through the wrapper and on the device.
    export struct SavedShaders
    {
        IDirect3DDevice9* device;
        IDirect3DDevice9* real;
        IDirect3DPixelShader9* ps = nullptr;
        IDirect3DVertexShader9* vs = nullptr;

        bool saved;
        explicit SavedShaders(IDirect3DDevice9* pDevice) : device(pDevice), real(RealDevice(pDevice)),
            saved(SUCCEEDED(real->GetPixelShader(&ps)) && SUCCEEDED(real->GetVertexShader(&vs))) {}

        bool Restore()
        {
            if (!saved) return false;
            saved = false;
            bool ok = SUCCEEDED(device->SetPixelShader(ps));
            ok &= SUCCEEDED(device->SetVertexShader(vs));
            if (real != device)
            {
                ok &= SUCCEEDED(real->SetPixelShader(ps));
                ok &= SUCCEEDED(real->SetVertexShader(vs));
            }
            return ok;
        }

        ~SavedShaders()
        {
            if (saved) Restore();
            SAFE_RELEASE(ps);
            SAFE_RELEASE(vs);
        }

        SavedShaders(const SavedShaders&) = delete;
        SavedShaders& operator=(const SavedShaders&) = delete;
    };

    // Geometry passes at the scene boundary share the draw state below.
    // The caller owns higher streams, samplers and shader constants.
    export class SavedSceneDraw
    {
        static constexpr D3DRENDERSTATETYPE states[] =
        {
            D3DRS_ZENABLE, D3DRS_ZWRITEENABLE, D3DRS_ZFUNC, D3DRS_ALPHABLENDENABLE, D3DRS_ALPHATESTENABLE,
            D3DRS_STENCILENABLE, D3DRS_CULLMODE, D3DRS_COLORWRITEENABLE, D3DRS_COLORWRITEENABLE1,
            D3DRS_SCISSORTESTENABLE, D3DRS_SRGBWRITEENABLE, D3DRS_FILLMODE, D3DRS_CLIPPLANEENABLE, D3DRS_CLIPPING,
            D3DRS_DEPTHBIAS, D3DRS_SLOPESCALEDEPTHBIAS, D3DRS_FOGENABLE, D3DRS_SEPARATEALPHABLENDENABLE,
        };
        IDirect3DDevice9* device;
        SavedVertexInput vertices;
        SavedShaders shaders;
        IDirect3DIndexBuffer9* indices = nullptr;
        const bool indexed;
        DWORD values[std::size(states)];
        bool saved;

    public:
        SavedFrameTargets targets;

        explicit SavedSceneDraw(IDirect3DDevice9* device, bool indexed = true) :
            device(device), vertices(device), shaders(device), indexed(indexed),
            saved(vertices && shaders.saved && (!indexed || SUCCEEDED(device->GetIndices(&indices)))), targets(device)
        {
            for (size_t i = 0; saved && i < std::size(states); ++i)
                saved = SUCCEEDED(device->GetRenderState(states[i], &values[i]));
            if (!targets) saved = false;
            if (!saved) targets.Discard();
        }

        ~SavedSceneDraw()
        {
            if (saved)
            {
                if (indexed) device->SetIndices(indices);
                for (size_t i = 0; i < std::size(states); ++i)
                    device->SetRenderState(states[i], values[i]);
            }
            SAFE_RELEASE(indices);
        }

        explicit operator bool() const { return saved; }
        SavedSceneDraw(const SavedSceneDraw&) = delete;
        SavedSceneDraw& operator=(const SavedSceneDraw&) = delete;
    };

    export constexpr UINT kPSConstCount = 224;

    // SSR.fx, AO.fx, Clouds.fx and SkyAtmosphere.fx use a pass-through
    // vertex shader with no parameters. Save the pixel registers touched by
    // the effect, leaving the game's vertex constants and bone palette alone.
    export template<UINT First, UINT Count>
    struct SavedPixelConstants
    {
        IDirect3DDevice9* device;
        static_assert(First + Count <= kPSConstCount);
        std::array<float, Count * 4> ps;
        const UINT count;
        const bool saved;

        explicit SavedPixelConstants(IDirect3DDevice9* pDevice, UINT registers = Count) : device(pDevice), count(registers),
            saved(!count || (count <= Count && SUCCEEDED(RealDevice(device)->GetPixelShaderConstantF(First, ps.data(), count)))) {}

        ~SavedPixelConstants()
        {
            if (!saved || !count) return;
            RageDirect3DDevice9::SetPixelConstantsBoth(device, First, ps.data(), count);
        }

        SavedPixelConstants(const SavedPixelConstants&) = delete;
        SavedPixelConstants& operator=(const SavedPixelConstants&) = delete;
    };

    export using SavedFullscreenConstants = SavedPixelConstants<0, kPSConstCount>;

    // Effects can overwrite even a matching state between setup and restore.
    export enum class StateScope { Effect, DirectDraw };

    // Sets the render states of a table (kSSRRenderStates and the like) and puts back what they were on destruction.
    export template <size_t N>
    class AppliedRenderStates
    {
    public:
        AppliedRenderStates(IDirect3DDevice9* device, const RenderStateValue (&states)[N], StateScope scope = StateScope::Effect)
            : device(device), states(states)
        {
            const bool direct = scope == StateScope::DirectDraw && device == RageDirect3DDevice9::GetRuntimeDevice();
            for (size_t i = 0; i < N; ++i)
            {
                if (FAILED(device->GetRenderState(states[i].state, &saved[i])))
                {
                    ready = false;
                    continue;
                }
                if (direct && saved[i] == states[i].value) continue;
                valid[i] = true;
                if (FAILED(device->SetRenderState(states[i].state, states[i].value))) ready = false;
            }
        }

        ~AppliedRenderStates()
        {
            for (size_t i = 0; i < N; ++i)
                if (valid[i]) device->SetRenderState(states[i].state, saved[i]);
        }

        explicit operator bool() const { return ready; }
        AppliedRenderStates(const AppliedRenderStates&) = delete;
        AppliedRenderStates& operator=(const AppliedRenderStates&) = delete;

    private:
        IDirect3DDevice9* device;
        const RenderStateValue (&states)[N];
        DWORD saved[N] = {};
        bool valid[N]{}, ready = true;
    };
}
