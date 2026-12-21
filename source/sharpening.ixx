module;

#include <common.hxx>
#include <algorithm>
#include <iterator>

export module sharpening;

import common;
import comvars;
import settings;
import postfxprofiler;
import postfxresources;
import screenquad;
import postfxstate;

using namespace PostFxProfiler;
using namespace PostFxPass;

// Sharpening (CAS) of the shown frame and in post processing.

export bool IsSharpeningActive()
{
    static auto sharpening = FusionFixSettings.GetRef("PREF_SHARPENING");
    return sharpening && sharpening->get() > 0 && PostFxResources.CAS_PS;
}

// Low, medium and high; the peak CAS weighs the neighbours with is -1 / lerp(8, 5, sharpness).
static float SharpeningPeak()
{
    static auto sharpening = FusionFixSettings.GetRef("PREF_SHARPENING");
    static constexpr float kSharpness[] = { 0.3f, 0.6f, 1.0f };
    const float sharpness = kSharpness[std::clamp(sharpening->get(), 1, 3) - 1];
    return -1.0f / (8.0f - 3.0f * sharpness);
}

// With frame generation: sharpening of a frame as it is shown (ApplyCASMasked in CAS.hlsl), from frame into target.
// Sharpened before it, the frame generation took the sharpened shadow under a moving car along with the ground and
// showed it twice. Present and hudLess tell the HUD, which is left as it is. On the D3D9 runtime's own device, at
// the end of the frame or, deferred, inside the next one; what it changes is put back. Not with a state block of all
// the state: made and applied twice a frame, that cost DXVK the capture and the binding of everything again.
export bool SharpenShownFrame(IDirect3DDevice9* device, IDirect3DTexture9* frame, IDirect3DTexture9* present, IDirect3DTexture9* hudLess,
    IDirect3DSurface9* target, float paperWhite)
{
    static auto sharpening = FusionFixSettings.GetRef("PREF_SHARPENING");
    auto& R = PostFxResources;
    D3DSURFACE_DESC desc{};
    if (!R.CASMasked_PS || !sharpening || sharpening->get() <= 0 || !device || !frame || !present || !hudLess || !target ||
        FAILED(target->GetDesc(&desc)))
        return false;

    static constexpr RenderStateValue states[] =
    {
        { D3DRS_ZENABLE, FALSE }, { D3DRS_ZWRITEENABLE, FALSE }, { D3DRS_STENCILENABLE, FALSE },
        { D3DRS_ALPHABLENDENABLE, FALSE }, { D3DRS_ALPHATESTENABLE, FALSE }, { D3DRS_SCISSORTESTENABLE, FALSE },
        { D3DRS_CULLMODE, D3DCULL_NONE }, { D3DRS_SRGBWRITEENABLE, FALSE }, { D3DRS_COLORWRITEENABLE, 0xF },
        { D3DRS_FOGENABLE, FALSE }, { D3DRS_CLIPPLANEENABLE, 0 }, { D3DRS_FILLMODE, D3DFILL_SOLID },
    };
    SavedVertexInput input(device);
    SavedShaders shaders(device);
    SavedPixelConstants<200, 2> constants(device);
    // When the pre-HUD capture is unavailable the caller passes Present
    // twice. Never compare the same texture to itself across all nine taps.
    const bool sdr = paperWhite <= 0.0f;
    const bool unmasked = present == hudLess && R.CASUnmasked_PS;
    const bool rendered = frame == present && (R.CASRendered_PS || (sdr && R.CASRenderedSDR_PS));
    auto* shader = sdr && R.CASMaskedSDR_PS ? R.CASMaskedSDR_PS : R.CASMasked_PS;
    if (unmasked) shader = R.CASUnmasked_PS;
    else if (rendered) shader = sdr && R.CASRenderedSDR_PS ? R.CASRenderedSDR_PS : R.CASRendered_PS;
    DWORD slots = 1u << 2;
    if (!unmasked) slots |= 1u << 4;
    if (!unmasked && !rendered) slots |= 1u << 3;
    SavedSamplerRange<2, 3> samplers(device, slots);
    AppliedRenderStates renderStates(device, states, StateScope::DirectDraw);
    SavedFrameTargets targets(device);
    const D3DVIEWPORT9 viewport{ 0, 0, desc.Width, desc.Height, 0.0f, 1.0f };
    if (!input || !samplers.saved || !shaders.saved || !constants.saved || !renderStates || !targets.DetachSecondary() ||
        FAILED(device->SetRenderTarget(0, target)) || FAILED(device->SetViewport(&viewport))) return false;

    IDirect3DTexture9* textures[] = { frame, present, hudLess };
    for (DWORD i = 0; i < std::size(textures); ++i)
    {
        const DWORD slot = 2 + i;
        if (!(slots & (1u << slot))) continue;
        if (!samplers.BindForDraw(slot, textures[i], D3DTEXF_POINT)) return false;
    }

    // scRGB uses 80 nits per unit. Set both CAS registers in one call.
    const float w = float(desc.Width), h = float(desc.Height);
    const float params[8] = {
        SharpeningPeak(), 0.0f, 0.0f, 0.0f,
        sdr ? 0.0f : 80.0f / paperWhite, sdr ? 1.0f : paperWhite / 80.0f, 1.0f / w, 1.0f / h
    };
    return SUCCEEDED(device->SetPixelShaderConstantF(200, params, 2)) &&
        SUCCEEDED(device->SetPixelShader(shader)) &&
        SUCCEEDED(device->SetVertexShader(nullptr)) && SUCCEEDED(device->SetFVF(kScreenVertexFVF)) &&
        SUCCEEDED(ScreenQuad::Full(w, h).Draw(device));
}

// NewPostFX owns the shaders, targets and sampler snapshot for this chain.
// Without AA the game's draw already put the unsharpened frame in the scratch texture.
export bool ApplySharpening(IDirect3DDevice9* device, IDirect3DVertexShader9* vs, IDirect3DTexture9* scratch,
    IDirect3DSurface9* scratchSurface, IDirect3DSurface9* backBuffer, bool inScratch)
{
    ProfilerScope timed(device, kProfPostSharpen);
    if (!inScratch && FAILED(device->StretchRect(backBuffer, nullptr, scratchSurface, nullptr, D3DTEXF_NONE)))
        return false;

    // c200 is shared with GGX lighting.
    SavedPixelConstants<200, 1> constants(device);
    static constexpr RenderStateValue states[] = { { D3DRS_SRGBWRITEENABLE, FALSE } };
    AppliedRenderStates linear(device, states);
    const float params[4] = { SharpeningPeak(), 0.0f, 0.0f, 0.0f };
    return constants.saved && linear && SUCCEEDED(device->SetRenderTarget(0, backBuffer)) &&
        BindDataSampler(device, 2, scratch, D3DTEXF_POINT) &&
        RageDirect3DDevice9::SetPixelConstantsBoth(device, 200, params, 1) &&
        SUCCEEDED(device->SetPixelShader(PostFxResources.CAS_PS)) && SUCCEEDED(device->SetVertexShader(vs)) &&
        SUCCEEDED(device->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 2));
}
