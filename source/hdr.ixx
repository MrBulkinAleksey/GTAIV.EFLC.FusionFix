module;

#include <common.hxx>
#include <dxvk_interop.hpp>
#include <renderer/display_transfer.hpp>

export module hdr;

import common;
import comvars;
import inireload;
import screenquad;
import postfxstate;
import settings;
import vtablepatch;

#define IDR_HDR_OUTPUT_PS 3101
#define IDR_SDR_OUTPUT_PS 3102

#ifndef SAFE_RELEASE
#define SAFE_RELEASE(p) { if (p) { (p)->Release(); (p)=NULL; } }
#endif

// HDR output through DXVK.
//
// With HDR enabled the device is created with a 16-bit float back buffer (DXVK has to unlock that format).
// The frame is composited exactly like in SDR, only nothing clips at 1.0 any more: the game's post
// processing writes gamma encoded color with highlights above 1.0 and the interface is drawn on top of it.
// The last pass of the frame converts the back buffer to scRGB, with paper white and a roll-off towards
// the peak brightness of the display, and the swap chain is switched to the extended sRGB color space.

// Brightness sliders of the HDR category of Display, in nits
namespace HDRBrightness
{
    constexpr float Step = 50.0f;
    constexpr float PeakMinimum = 50.0f;
    constexpr float PeakMaximum = 4000.0f;
    constexpr float PeakDefault = 1000.0f;
    constexpr float PaperWhiteMinimum = 50.0f;    // "Game/UI Brightness": brightness of the SDR white of the game and the interface
    constexpr float PaperWhiteMaximum = 500.0f;
    constexpr float PaperWhiteDefault = 200.0f;   // close to 203, the BT.2408 reference white
}

export namespace HDROutput
{
    // The SDR gamma and scRGB output passes share one profiler slot.
    inline void (*ProfileOutput)(IDirect3DDevice9* device, bool begin) = nullptr;
}

class HDR
{
public:
    static inline bool bFormatsUnlocked = false;
    static inline bool bBackBufferFloat = false;
    static inline bool bOutputActive = false;         // swap chain is in the extended sRGB color space
    static inline bool frameSucceeded = false;
    using OutputSettings = RenderScene::DisplayTransfer;
    static inline OutputSettings captureSettings{}, displaySettings{};
    static inline bool colorSpaceDirty = true;
    static inline float fPeak = HDRBrightness::PeakDefault;
    static inline float fPaperWhite = HDRBrightness::PaperWhiteDefault;
    static inline float fRollOffStart = 0.8f;
    static inline D3DPRESENT_PARAMETERS* pPresentParams = nullptr;
    static inline D3DFORMAT OriginalBackBufferFormat = D3DFMT_UNKNOWN;

    static inline D3DSURFACE_DESC outputDesc{};
    static inline PostFxPass::ColorTarget composite;
    static inline IDirect3DPixelShader9* hdrPS = nullptr;
    static inline IDirect3DPixelShader9* sdrPS = nullptr;
    static inline DWORD failedAt = 0;

    // The game has a preference named PREF_HDR of its own
    static constexpr auto PreferenceName = "PREF_HDR_OUTPUT";

    // The display mode the game switches to before the next frame, with a full device reset (resolution change)
    static inline int32_t* pRequestedWidth = nullptr;
    static inline int32_t* pRequestedHeight = nullptr;
    static inline int32_t* pRequestedRefreshRate = nullptr;
    static inline int32_t* pRefreshRate = nullptr;

    static bool IsEnabled()
    {
        static auto hdr = FusionFixSettings.GetRef(PreferenceName);
        return hdr && hdr->get();
    }

    // DXVK with a display in HDR mode, the extended sRGB color space is also available through HDR10
    static bool IsSupported()
    {
        auto device = bFormatsUnlocked ? rage::grcDevice::GetD3DDevice() : nullptr;
        IDirect3DSwapChain9* swapChain = nullptr;
        if (!device || FAILED(device->GetSwapChain(0, &swapChain)) || !swapChain)
            return false;

        bool supported = false;
        ID3D9VkExtSwapchain* ext = nullptr;
        if (SUCCEEDED(swapChain->QueryInterface(__uuidof(ID3D9VkExtSwapchain), reinterpret_cast<void**>(&ext))) && ext)
        {
            supported = ext->CheckColorSpaceSupport(VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT);
            ext->Release();
        }
        swapChain->Release();
        return supported;
    }

    // The back buffer format only changes with a device reset: the game resets the device in the current mode.
    // Without DXVK the present parameters are unknown, the game's screen size stands in for them.
    static void RequestReset()
    {
        if (!pRequestedWidth || *pRequestedWidth != 0)
            return;
        int32_t width = pPresentParams ? static_cast<int32_t>(pPresentParams->BackBufferWidth) : 0;
        int32_t height = pPresentParams ? static_cast<int32_t>(pPresentParams->BackBufferHeight) : 0;
        if ((!width || !height) && rage::grcDevice::ms_nActiveWidth && rage::grcDevice::ms_nActiveHeight)
        {
            width = *rage::grcDevice::ms_nActiveWidth;
            height = *rage::grcDevice::ms_nActiveHeight;
        }
        if (width <= 0 || height <= 0)
            return;
        *pRequestedHeight = height;
        *pRequestedRefreshRate = *pRefreshRate;
        *pRequestedWidth = width;
    }

    static void OnOutputChanged(int32_t)
    {
        colorSpaceDirty = true;
        if (bFormatsUnlocked && bBackBufferFloat != IsEnabled())
            RequestReset();
    }

    static float GetPaperWhite()
    {
        return fPaperWhite;
    }

    static float GetPeak()
    {
        return fPeak;
    }

    // Saved in nits in the [HDR] section of the cfg, with the other menu settings
    static void LoadBrightness()
    {
        CIniReader cfg(CSettings::GetConfigPath());
        auto snap = [](int32_t value, float minimum, float maximum)
        {
            return std::clamp(std::round(value / HDRBrightness::Step) * HDRBrightness::Step, minimum, maximum);
        };
        fPeak = snap(cfg.ReadInteger("HDR", "PeakBrightnessNits", static_cast<int32_t>(HDRBrightness::PeakDefault)),
            HDRBrightness::PeakMinimum, HDRBrightness::PeakMaximum);
        fPaperWhite = snap(cfg.ReadInteger("HDR", "GameBrightnessNits", static_cast<int32_t>(HDRBrightness::PaperWhiteDefault)),
            HDRBrightness::PaperWhiteMinimum, HDRBrightness::PaperWhiteMaximum);
    }

    static void SetBrightness(float& target, float value, const char* key)
    {
        target = value;
        CIniReader cfg(CSettings::GetConfigPath());
        cfg.WriteInteger("HDR", key, static_cast<int32_t>(value), true);
        // The HDR metadata of the swap chain follows
        colorSpaceDirty = true;
    }

    // ---------------------------------------------------------------------------------------------
    // Device creation

    static void ApplyBackBufferFormat(D3DPRESENT_PARAMETERS* pp)
    {
        if (!pp)
            return;

        if (pp->BackBufferFormat != D3DFMT_A16B16G16R16F)
            OriginalBackBufferFormat = pp->BackBufferFormat;

        if (bFormatsUnlocked && IsEnabled())
            pp->BackBufferFormat = D3DFMT_A16B16G16R16F;
        else if (pp->BackBufferFormat == D3DFMT_A16B16G16R16F && OriginalBackBufferFormat != D3DFMT_UNKNOWN)
            pp->BackBufferFormat = OriginalBackBufferFormat;

        // Render targets recreated after the reset follow the new format
        bBackBufferFloat = pp->BackBufferFormat == D3DFMT_A16B16G16R16F;
    }

    static inline HRESULT(__stdcall* RealCreateDevice)(IDirect3D9*, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS*, IDirect3DDevice9**) = nullptr;
    static HRESULT __stdcall CreateDevice(IDirect3D9* d3d, UINT adapter, D3DDEVTYPE type, HWND window, DWORD flags, D3DPRESENT_PARAMETERS* pp, IDirect3DDevice9** device)
    {
        pPresentParams = pp;
        ApplyBackBufferFormat(pp);

        auto hr = RealCreateDevice(d3d, adapter, type, window, flags, pp, device);
        if (FAILED(hr) && pp && pp->BackBufferFormat == D3DFMT_A16B16G16R16F && OriginalBackBufferFormat != D3DFMT_UNKNOWN)
        {
            // HDR back buffer refused, keep the game running in SDR
            pp->BackBufferFormat = OriginalBackBufferFormat;
            hr = RealCreateDevice(d3d, adapter, type, window, flags, pp, device);
        }

        bBackBufferFloat = SUCCEEDED(hr) && pp && pp->BackBufferFormat == D3DFMT_A16B16G16R16F;
        colorSpaceDirty = true;
        return hr;
    }

    static void OnDirect3DCreated(IDirect3D9* d3d)
    {
        if (!d3d)
            return;

        ID3D9VkExtInterface* ext = nullptr;
        if (FAILED(d3d->QueryInterface(__uuidof(ID3D9VkExtInterface), reinterpret_cast<void**>(&ext))) || !ext)
            return;

        ext->UnlockAdditionalFormats();
        ext->Release();
        bFormatsUnlocked = true;

        auto vtable = *reinterpret_cast<void***>(d3d);
        constexpr auto CreateDeviceIndex = 16;
        PatchVTable(vtable, CreateDeviceIndex, RealCreateDevice, &CreateDevice);
    }

    // ---------------------------------------------------------------------------------------------
    // Swap chain color space

    static bool ApplyColorSpace(IDirect3DDevice9* device)
    {
        IDirect3DSwapChain9* swapChain = nullptr;
        if (FAILED(device->GetSwapChain(0, &swapChain)) || !swapChain) return false;
        IDirect3DSurface9* buffer = nullptr;
        D3DSURFACE_DESC desc{};
        const bool described = SUCCEEDED(swapChain->GetBackBuffer(0, D3DBACKBUFFER_TYPE_MONO, &buffer)) && buffer &&
            SUCCEEDED(buffer->GetDesc(&desc));
        SAFE_RELEASE(buffer);
        if (!described)
        {
            swapChain->Release();
            return false;
        }

        if (desc.Width != outputDesc.Width || desc.Height != outputDesc.Height || desc.Format != outputDesc.Format)
            ReleaseComposite();
        outputDesc = desc;
        bBackBufferFloat = desc.Format == D3DFMT_A16B16G16R16F;
        const bool wanted = IsEnabled() && bBackBufferFloat;
        bOutputActive = false;
        ID3D9VkExtSwapchain* ext = nullptr;
        if (SUCCEEDED(swapChain->QueryInterface(__uuidof(ID3D9VkExtSwapchain), reinterpret_cast<void**>(&ext))) && ext)
        {
            if (wanted && ext->CheckColorSpaceSupport(VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT) &&
                SUCCEEDED(ext->SetColorSpace(VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT)))
            {
                VkHdrMetadataEXT metadata{};
                metadata.sType = VK_STRUCTURE_TYPE_HDR_METADATA_EXT;
                metadata.displayPrimaryRed = { 0.640f, 0.330f };
                metadata.displayPrimaryGreen = { 0.300f, 0.600f };
                metadata.displayPrimaryBlue = { 0.150f, 0.060f };
                metadata.whitePoint = { 0.3127f, 0.3290f };
                metadata.maxLuminance = std::max(GetPeak(), GetPaperWhite());
                metadata.minLuminance = 0.0f;
                metadata.maxContentLightLevel = metadata.maxLuminance;
                metadata.maxFrameAverageLightLevel = GetPaperWhite();
                ext->SetHDRMetaData(&metadata);
                bOutputActive = true;
            }
            else
            {
                ext->SetColorSpace(VK_COLOR_SPACE_SRGB_NONLINEAR_KHR);
            }
            ext->Release();
        }
        swapChain->Release();
        colorSpaceDirty = false;
        return true;
    }

    // ---------------------------------------------------------------------------------------------
    // Output pass

    static void ReleaseComposite()
    {
        composite.Release();
        failedAt = 0;
    }

    static bool CreateResources(IDirect3DDevice9* device, IDirect3DPixelShader9*& shader)
    {
        if (shader && composite) return true;
        if (PostFxPass::PassTargetCoolingDown(failedAt)) return false;
        if (!shader)
        {
            HMODULE hm = nullptr;
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&CreateResources, &hm);
            const auto id = bOutputActive ? IDR_HDR_OUTPUT_PS : IDR_SDR_OUTPUT_PS;
            if (auto hRes = FindResourceW(hm, MAKEINTRESOURCEW(id), RT_RCDATA))
                if (auto hGlob = LoadResource(hm, hRes))
                    if (auto buffer = LockResource(hGlob))
                        device->CreatePixelShader(static_cast<const DWORD*>(buffer), &shader);
        }
        // Keep the swap chain's quantization for both draws. The pre-HUD
        // target may be FP16 even when the displayed frame is SDR.
        if (!shader || (!composite && !composite.Create(device, outputDesc.Width, outputDesc.Height, outputDesc.Format)))
        {
            failedAt = PostFxPass::PassTargetFailureTime();
            return false;
        }
        failedAt = 0;
        return true;
    }

    static OutputSettings CurrentSettings()
    {
        static auto gamma = FusionFixSettings.GetRef("PREF_CONSOLE_GAMMA");
        return OutputSettings::FromSettings(bOutputActive, gamma ? std::clamp(gamma->get(), 0, 2) : 0,
            GetPaperWhite(), GetPeak(), fRollOffStart);
    }

    // Stage once in the swap chain format. The display writes back into
    // the source, while the pre-HUD draw writes directly to the FG input.
    static bool RenderOutputPass(IDirect3DDevice9* device, const OutputSettings& settings,
        IDirect3DSurface9* source, IDirect3DSurface9* destination)
    {
        auto& shader = settings.hdr ? hdrPS : sdrPS;
        if (!CreateResources(device, shader)) return false;
        SavedFrameTargets targets(device);
        if (!source) source = targets.Primary();
        D3DSURFACE_DESC desc{};
        if (!targets || !source || FAILED(source->GetDesc(&desc)) ||
            desc.Width != outputDesc.Width || desc.Height != outputDesc.Height ||
            (settings.hdr && desc.Format != D3DFMT_A16B16G16R16F) ||
            FAILED(device->StretchRect(source, nullptr, composite.surface, nullptr, D3DTEXF_POINT)))
        {
            targets.Discard();
            return false;
        }
        if (!targets.DetachSecondary() || (destination && FAILED(device->SetRenderTarget(0, destination))))
            return false;

        using namespace PostFxPass;
        SavedVertexInput input(device);
        SavedShaders shaders(device);
        SavedPixelConstants<0, 1> savedConstants(device);
        SavedSamplerRange<0, 1> sampler(device);
        AppliedRenderStates states(device, kSSRRenderStates, StateScope::DirectDraw);
        if (!input || !shaders.saved || !savedConstants.saved || !sampler.saved || !states) return false;

        float constants[4] = { float(desc.Width), float(desc.Height), 0.f, float(settings.gamma) };
        if (settings.hdr)
        {
            constants[0] = settings.paperWhite / 80.0f;
            constants[1] = settings.peak / settings.paperWhite;
            constants[2] = settings.rollOffStart;
        }

        D3DVIEWPORT9 viewport = { 0, 0, desc.Width, desc.Height, 0.0f, 1.0f };
        const bool drawn = SUCCEEDED(device->SetViewport(&viewport)) &&
            sampler.BindForDraw(0, composite.texture, D3DTEXF_POINT) &&
            SUCCEEDED(device->SetPixelShader(shader)) && RageDirect3DDevice9::SetPixelConstantsBoth(device, 0, constants, 1) &&
            SUCCEEDED(device->SetVertexShader(nullptr)) && SUCCEEDED(device->SetFVF(kScreenVertexFVF)) &&
            SUCCEEDED(ScreenQuad::Full(float(desc.Width), float(desc.Height)).Draw(device));
        return targets.Restore() && drawn;
    }

    static bool RenderOutput(IDirect3DDevice9* device, const OutputSettings& settings,
        IDirect3DSurface9* source, IDirect3DSurface9* destination)
    {
        if (HDROutput::ProfileOutput) HDROutput::ProfileOutput(device, true);
        const bool ok = RenderOutputPass(device, settings, source, destination);
        if (HDROutput::ProfileOutput) HDROutput::ProfileOutput(device, false);
        return ok;
    }

    static bool RenderDisplay()
    {
        auto* device = rage::grcDevice::GetD3DDevice();
        if (!device || (colorSpaceDirty && !ApplyColorSpace(device))) return false;
        displaySettings = CurrentSettings();
        if (!displaySettings.NeedsShader())
        {
            if (composite || failedAt) ReleaseComposite();
            return true;
        }
        return RenderOutput(device, displaySettings, nullptr, nullptr);
    }

public:
    HDR()
    {
        FusionFix::onInitEvent() += []()
        {
            auto readOutput = [](CIniReader& ini)
            {
                fRollOffStart = std::clamp(IniReload::ReadFinite(ini, "HDR", "RollOffStart", 0.8f), 0.0f, 1.0f);
            };
            CIniReader iniReader("");
            readOutput(iniReader);
            IniReload::Add(readOutput);

            // An HDR category of Display. Turning HDR on or off resets the device with the other back buffer format,
            // the brightness values take effect immediately.
            FusionFixSettings.RegisterPreference(PreferenceName, 1, 0, "HDR", "HDR", OnOutputChanged);
            LoadBrightness();

            for (auto screen : { CSettings::MenuScreen::Display, CSettings::MenuScreen::TitleDisplay })
            {
                auto category = FusionFixSettings.AddCategory(screen, "HDR", "MO_DEF");
                if (category == CSettings::MenuScreen::Invalid)
                    continue;
                FusionFixSettings.AddToggle(category, "HDR", PreferenceName);
                FusionFixSettings.AddSlider(category, "Peak Brightness", HDRBrightness::PeakMinimum, HDRBrightness::PeakMaximum, HDRBrightness::Step,
                    [] { return fPeak; }, [](float value) { SetBrightness(fPeak, value, "PeakBrightnessNits"); });
                FusionFixSettings.AddSlider(category, "Game/UI Brightness", HDRBrightness::PaperWhiteMinimum, HDRBrightness::PaperWhiteMaximum,
                    HDRBrightness::Step, [] { return fPaperWhite; }, [](float value) { SetBrightness(fPaperWhite, value, "GameBrightnessNits"); });
            }

            // HDR can be turned on with the Vulkan graphics API while Windows HDR is on. The saved choice comes back
            // once it's available, checked when the menu opens.
            FusionFixSettings.SetAvailability(PreferenceName, [](int32_t value) -> bool
            {
                return value == 0 || IsSupported();
            });
            FusionFix::onMenuEnterEvent() += []()
            {
                FusionFixSettings.RefreshAvailability(PreferenceName);
            };

            // Requested display mode: width, height and refresh rate, and the refresh rate of the current mode
            auto pattern = find_pattern("8B 15 ? ? ? ? 85 D2 74 ? A1 ? ? ? ? 8B 0D ? ? ? ? A3 ? ? ? ? A3 ? ? ? ? A1 ? ? ? ? 85 C9 0F 45 C1",
                "A1 ? ? ? ? 3B C3 74 ? 8B 0D ? ? ? ? 3B CB 8B 15 ? ? ? ? A3 ? ? ? ? 89 15 ? ? ? ? 89 0D ? ? ? ? A3 ? ? ? ? 89 15 ? ? ? ? 74 ? 89 0D");
            if (!pattern.empty())
            {
                bool legacy = *pattern.get_first<uint8_t>(0) == 0xA1;
                pRequestedWidth = *pattern.get_first<int32_t*>(legacy ? 1 : 2);
                pRequestedHeight = *pattern.get_first<int32_t*>(legacy ? 19 : 11);
                pRequestedRefreshRate = *pattern.get_first<int32_t*>(legacy ? 11 : 17);
                pRefreshRate = *pattern.get_first<int32_t*>(legacy ? 55 : 32);
            }

            // Unlock the float back buffer in DXVK as soon as the game has its IDirect3D9
            pattern = hook::pattern("C6 05 ? ? ? ? 00 FF 15 ? ? ? ? 8B C8 89 0D");
            if (!pattern.empty())
            {
                static auto Direct3DCreated = safetyhook::create_mid(pattern.get_first(13), [](SafetyHookContext& regs)
                {
                    OnDirect3DCreated(reinterpret_cast<IDirect3D9*>(regs.eax));
                });
            }
            else
            {
                pattern = hook::pattern("C6 05 ? ? ? ? 00 E8 ? ? ? ? 3B C6 A3");
                if (!pattern.empty())
                {
                    static auto Direct3DCreated = safetyhook::create_mid(pattern.get_first(12), [](SafetyHookContext& regs)
                    {
                        OnDirect3DCreated(reinterpret_cast<IDirect3D9*>(regs.eax));
                    });
                }
            }

            FusionFix::onBeforeReset() += []()
            {
                ReleaseComposite();
                SAFE_RELEASE(hdrPS);
                SAFE_RELEASE(sdrPS);
                outputDesc = {};
                frameSucceeded = false;
                bOutputActive = false;
                ApplyBackBufferFormat(pPresentParams);
                colorSpaceDirty = true;
            };

            FusionFix::onAfterEndScene() += []()
            {
                frameSucceeded = RenderDisplay();
            };
        };
    }
} HDR;

export namespace DisplayMode
{
    // A device reset in the current display mode before a coming frame: the render targets are created again
    void RequestReset()
    {
        HDR::RequestReset();
    }
}

export namespace HDROutput
{
    // The frame goes to the display in HDR: SDR tone mapping has to stay off
    bool IsActive()
    {
        return HDR::bOutputActive && HDR::bBackBufferFloat;
    }

    // The back buffer is 16-bit float, intermediate targets that are copied into it should be as well
    bool IsBackBufferFloat()
    {
        return HDR::bBackBufferFloat;
    }

    // Prepare and Generate use the same reset even on a live gamma change.
    // Leave the upscaler's pre-transfer history intact.
    bool BeginCaptureNeedsReset()
    {
        HDR::captureSettings = HDR::CurrentSettings();
        return !HDR::frameSucceeded || HDR::captureSettings != HDR::displaySettings;
    }

    float CapturePeakNits()
    {
        return HDR::captureSettings.peak;
    }

    // CAS receives the white level of the actual display draw. A failed
    // output pass leaves the back buffer in the game's gamma space.
    float DisplayPaperWhiteNits()
    {
        return HDR::frameSucceeded ? HDR::displaySettings.paperWhite : 0.0f;
    }

    bool CaptureReady()
    {
        return !HDR::colorSpaceDirty;
    }

    bool CaptureBeforeHud(IDirect3DDevice9* device, IDirect3DSurface9* source, const PostFxPass::ColorTarget& destination)
    {
        if (!device || !source || !destination || !CaptureReady()) return false;
        if (!HDR::captureSettings.NeedsShader())
            return SUCCEEDED(device->StretchRect(source, nullptr, destination.surface, nullptr, D3DTEXF_POINT));
        // The caller has sized the capture to the source. HDR also needs
        // float storage to preserve highlights above paper white.
        if (HDR::captureSettings.hdr &&
            !destination.Matches(HDR::outputDesc.Width, HDR::outputDesc.Height, D3DFMT_A16B16G16R16F))
            return false;
        return HDR::RenderOutput(device, HDR::captureSettings, source, destination.surface);
    }

    // A settings change between the two draws would make the entire
    // frame look like HUD to interpolation and masked sharpening.
    bool CaptureMatchesDisplay()
    {
        return HDR::frameSucceeded && HDR::captureSettings == HDR::displaySettings;
    }
}
