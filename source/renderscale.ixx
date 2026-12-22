module;

#include <common.hxx>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <iterator>
#include <mutex>
#include <string_view>

#include "FusionLog.hpp"
#include "renderer/ray_budget.hpp"
#include "renderer/resize_targets.hpp"
#include "renderer/resolution_budget.hpp"

export module renderscale;

import common;
import comvars;
import hdr;
import inireload;
import postfxstate;
import settings;
import upscaler;
import vtablepatch;

// Render scale: the scene renders at a fraction of the screen size and DLSS or FSR upscales it.
//
// - The fraction is the Upscaler Quality of the menu, with DLAA or FSR as the antialiasing and the upscaler
//   available. It's decided when the game creates its targets; a change resets the device in the current display
//   mode, which creates them again.
// - The scene's targets are created smaller: the G-buffer, the material ID target, the depth buffers and
//   FullScreenCopy, which the lighting, water, fog and transparent geometry draw into. Everything else, the
//   post processing and the interface included, keeps the screen size.
// - The game rarely sets viewports itself: SetRenderTarget sets one the size of the target. Where it sets one the
//   size of the screen on a smaller target, it's scaled to the target, and so are scissor rectangles.
// - Shaders that turn the pixel position into texture coordinates divide it by globalScreenSize or, for the
//   lights, deferredLightScreenSize. The game computes both from the screen size; from the G-buffer pass of the
//   main scene to the post processing they get the render size. Frames without a scene, like menus, keep the
//   screen size.
// - A target of the screen size with the smaller depth buffer (the interface draws into the back buffer with
//   _BACK_ZBUFFER_) gets a depth buffer of the screen size instead.
// - Post processing starts with the scene upscaled into a texture of the screen size, which then stands in for
//   FullScreenCopy until the frame ends (see BeginPost in postfx.ixx).

export namespace RenderScale
{
    // For a trace (PostFX's SSR trace sets it): every depth buffer the hooks put in the game's place and every clear
    // of a depth buffer, with the depth buffer, the bound target 0 and the clear flags (0 for a swap).
    inline void (*TraceDepth)(const char* what, IDirect3DSurface9* depth, IDirect3DSurface9* target, DWORD flags) = nullptr;

    // Dynamic resolution: called on the render thread after the scene's targets were resized, to recreate the temporal
    // resources at the new size (set by the post processing, which owns them)
    struct ResizeCopies
    {
        std::array<IDirect3DTexture9*, 5> screen{};
        std::array<IDirect3DTexture9*, 4> temporal{};

        void KeepScreen(decltype(screen) inputs)
        {
            RenderScene::RetainPendingCopies(inputs, Upscaler::TargetCopiesComplete);
            screen = inputs;
        }

        void KeepTemporal(decltype(temporal) inputs)
        {
            RenderScene::RetainPendingCopies(inputs, Upscaler::TargetCopiesComplete);
            temporal = inputs;
        }
    };
    inline void (*OnDynamicResize)(uint32_t width, uint32_t height, ResizeCopies& retained) = nullptr;
}

namespace
{
    float fScale = 1.0f;             // of the targets the game creates, decided at their first one
    bool bScaleDecided = false;
    float fRequestedScale = 0.0f;    // the scale a device reset was asked for, so it's asked once
    bool bActive = false;            // the scene's targets were created at the render size
    bool bInScene = false;           // from the G-buffer pass of the main scene to the post processing
    bool bInPost = false;            // FullScreenCopy is the full size texture, until the frame ends
    uint32_t DisplayWidth = 0;
    uint32_t DisplayHeight = 0;
    uint32_t RenderWidth = 0;
    uint32_t RenderHeight = 0;

    // Dynamic resolution (FSR): the scene's targets are made at the quality's render size (the max) and resized to a
    // smaller one at runtime without a device reset, the upscaler keeping its context. The max stays for the whole
    // session; RenderWidth/RenderHeight are the size of the moment.
    bool bDynamic = false;             // [ANTIALIASING] DynamicResolution
    uint32_t MaxRenderWidth = 0;
    uint32_t MaxRenderHeight = 0;
    RenderScene::ResolutionBudget resolution;
    int targetFps = 0;
    bool adaptiveEffects = false;
    bool rayTimingRequested = false;
    bool rayDebugView = false;
    float configuredRayMs = 3.f;
    RenderScene::RayBudget rayBudget;
    uint64_t resumeTimingsAt = 0;
    uint64_t retryResizeAt = 0;
    uint64_t nextResizeWarning = 0;
    RenderScene::TimingWindow sceneWindow;
    struct Timer
    {
        IDirect3DQuery9 *start{}, *stop{}, *freq{};
        uint32_t dxrUs{};
        bool pending{}, discard{};
        void Release()
        {
            if (start) start->Release();
            if (stop) stop->Release();
            if (freq) freq->Release();
            *this = {};
        }
    };
    Timer timers[6]{};
    unsigned timerSlot = 0;
    bool timing = false, timerUnsupported = false;

    constexpr std::string_view ScaledTargets[] =
    {
        "_DEFERRED_GBUFFER_0_", "_DEFERRED_GBUFFER_1_", "_DEFERRED_GBUFFER_2_", "_DEFERRED_GBUFFER_3_", "_DEFERRED_GBUFFER_1_COPY",
        "_STENCIL_BUFFER_", "_BACK_ZBUFFER_", "FullScreenCopy",
    };

    // A resize retires one owning resource per unique target. A texture's
    // level-zero surface is a borrowed alias, never a second owner.
    IDirect3DResource9* retiredTargets[std::size(ScaledTargets)]{};
    RenderScale::ResizeCopies retiredCopies{};
    IDirect3DQuery9* retiredFence = nullptr;
    enum class Retirement { Idle, Scene, Copies, Failed };
    Retirement retirement = Retirement::Idle;

    template<class Complete>
    void CollectRetired(Complete complete)
    {
        bool empty = RenderScene::CollectResizeTargets(retiredTargets, complete);
        empty &= RenderScene::CollectResizeTargets(retiredCopies.screen, complete);
        empty &= RenderScene::CollectResizeTargets(retiredCopies.temporal, complete);
        if (empty) retirement = Retirement::Idle;
    }

    // FullScreenCopy at the screen size, and the targets FullScreenCopy had at the render size. The game
    // leaves mD3DSurface of its targets empty at times, the scene's surface is taken from its texture.
    PostFxPass::ColorTarget PostOutput;
    rage::grcRenderTargetPC* SwappedRT = nullptr;
    IDirect3DTexture9* SceneTexture = nullptr;
    IDirect3DSurface9* SceneSurface = nullptr;      // mD3DSurface as the game had it
    IDirect3DSurface9* SceneLevel = nullptr;        // level 0 of SceneTexture, referenced

    // GTAIV.EFLC.FusionFix.RenderScale.log next to the plugin (FusionLog): the sizes, the hooks, and why the post
    // processing could not start at the screen size, each reason once
    void Log(const char* format, ...)
    {
        va_list args;
        va_start(args, format);
        FusionLog::WriteV("RenderScale", "", format, args);
        va_end(args);
    }

    void LogOnce(int reason, const char* message)
    {
        static uint32_t logged = 0;
        if (logged & (1u << reason))
            return;
        logged |= 1u << reason;
        Log("%s", message);
    }

    // Depth buffer of the screen size for targets of the screen size, and the scene's one it stands in for
    IDirect3DSurface9* FullDepth = nullptr;
    DWORD fullDepthFailedAt = 0;
    IDirect3DSurface9* SceneDepth = nullptr;
    // Made and released under this lock: while the game loads, the main thread draws the loading screens as the render
    // thread draws too, and both made a full size depth buffer at once; the one written over had no owner left and
    // failed every device reset after it with D3DERR_INVALIDCALL (DD3D80), when the game started at a render scale
    std::mutex FullDepthMutex;

    // Upscaler Quality: native (DLAA), quality, balanced, performance, ultra performance
    constexpr float QualityScales[] = { 1.0f, 0.667f, 0.58f, 0.5f, 0.333f };

    float DesiredScale()
    {
        static auto antialiasing = FusionFixSettings.GetRef("PREF_ANTIALIASING");
        static auto quality = FusionFixSettings.GetRef("PREF_UPSCALER_QUALITY");
        if (!antialiasing || !quality)
            return 1.0f;
        auto mode = antialiasing->get();
        if (mode != FusionFixSettings.AntialiasingText.eDLAA && mode != FusionFixSettings.AntialiasingText.eFSR)
            return 1.0f;
        // While the helper starts the upscaler counts as there
        auto backend = mode == FusionFixSettings.AntialiasingText.eDLAA ? Upscaler::Backend::DLSS : Upscaler::Backend::FSR;
        if (!Upscaler::MayBeAvailable(backend))
            return 1.0f;
        return QualityScales[std::clamp(quality->get(), 0, static_cast<int32_t>(std::size(QualityScales)) - 1)];
    }

    void DecideScale()
    {
        if (bScaleDecided)
            return;
        fScale = DesiredScale();
        bScaleDecided = true;
        // What the scale was decided from: a scale decided before the upscaler's answer or the settings had to be
        // put right with a device reset, which in the menu made the next loading much longer
        static auto antialiasing = FusionFixSettings.GetRef("PREF_ANTIALIASING");
        static auto quality = FusionFixSettings.GetRef("PREF_UPSCALER_QUALITY");
        Log("scale %.3f decided: antialiasing %d, quality %d, upscaler %s, FSR %s, DLSS %s, thread %lu", fScale,
            antialiasing ? antialiasing->get() : -1, quality ? quality->get() : -1, Upscaler::IsSettled() ? "settled" : "starting",
            Upscaler::IsAvailable(Upscaler::Backend::FSR) ? "yes" : "no", Upscaler::IsAvailable(Upscaler::Backend::DLSS) ? "yes" : "no",
            GetCurrentThreadId());
    }

    uint32_t Scaled(uint32_t size)
    {
        return std::max(1u, static_cast<uint32_t>(std::lround(static_cast<double>(size) * fScale)));
    }

    void CreateRTSize(const char* name, uint32_t& width, uint32_t& height)
    {
        DecideScale();
        if (fScale >= 1.0f || !rage::grcDevice::ms_nActiveWidth || !rage::grcDevice::ms_nActiveHeight)
            return;
        auto screenWidth = static_cast<uint32_t>(*rage::grcDevice::ms_nActiveWidth);
        auto screenHeight = static_cast<uint32_t>(*rage::grcDevice::ms_nActiveHeight);
        if (width != screenWidth || height != screenHeight)
            return;
        if (std::find(std::begin(ScaledTargets), std::end(ScaledTargets), std::string_view(name)) == std::end(ScaledTargets))
            return;

        DisplayWidth = screenWidth;
        DisplayHeight = screenHeight;
        RenderWidth = Scaled(screenWidth);
        RenderHeight = Scaled(screenHeight);
        // The largest render size of the session: dynamic resolution only goes below it
        MaxRenderWidth = RenderWidth;
        MaxRenderHeight = RenderHeight;
        width = RenderWidth;
        height = RenderHeight;
        if (!bActive || std::string_view(name) == "FullScreenCopy")
            Log("%s: %ux%u for a %ux%u screen", name, RenderWidth, RenderHeight, DisplayWidth, DisplayHeight);
        bActive = true;
    }

    bool SurfaceSize(IDirect3DSurface9* surface, uint32_t& width, uint32_t& height)
    {
        D3DSURFACE_DESC desc{};
        if (!surface || FAILED(surface->GetDesc(&desc)))
            return false;
        width = desc.Width;
        height = desc.Height;
        return true;
    }

    // ---------------------------------------------------------------------------------------------
    // Device hooks

    constexpr int SetRenderTargetIndex = 37;
    constexpr int SetDepthStencilSurfaceIndex = 39;
    constexpr int GetDepthStencilSurfaceIndex = 40;
    constexpr int ClearIndex = 43;
    constexpr int SetViewportIndex = 47;
    constexpr int SetScissorRectIndex = 75;

    HRESULT(__stdcall* RealSetRenderTarget)(IDirect3DDevice9*, DWORD, IDirect3DSurface9*) = nullptr;
    HRESULT(__stdcall* RealSetDepthStencilSurface)(IDirect3DDevice9*, IDirect3DSurface9*) = nullptr;
    HRESULT(__stdcall* RealGetDepthStencilSurface)(IDirect3DDevice9*, IDirect3DSurface9**) = nullptr;
    HRESULT(__stdcall* RealClear)(IDirect3DDevice9*, DWORD, const D3DRECT*, DWORD, D3DCOLOR, float, DWORD) = nullptr;
    HRESULT(__stdcall* RealSetViewport)(IDirect3DDevice9*, const D3DVIEWPORT9*) = nullptr;
    HRESULT(__stdcall* RealSetScissorRect)(IDirect3DDevice9*, const RECT*) = nullptr;
    void** HookedVTable = nullptr;

    // The bound render target 0 and depth buffer with their sizes, kept by the device hooks so that the thousands of
    // calls a frame don't ask the device. Unknown after a reset, until the next call sets them.
    struct Bound
    {
        IDirect3DSurface9* surface = nullptr;
        uint32_t width = 0;
        uint32_t height = 0;
        bool known = false;

        void Set(IDirect3DSurface9* s)
        {
            surface = s;
            width = height = 0;
            // Native resolution needs the pointer for tracing, never the
            // descriptor. If scaling starts, refresh from the live binding.
            if (bActive && s) SurfaceSize(s, width, height);
            known = true;
        }

        bool NeedsQuery() const
        {
            return !known || (bActive && surface && !width);
        }
    };
    Bound BoundTarget;
    Bound BoundDepth;

    // Size of render target 0
    bool TargetSize(IDirect3DDevice9* device, uint32_t& width, uint32_t& height)
    {
        if (BoundTarget.NeedsQuery())
        {
            IDirect3DSurface9* rt = nullptr;
            if (FAILED(device->GetRenderTarget(0, &rt)))
                return false;
            BoundTarget.Set(rt);
            if (rt)
                rt->Release();
        }
        width = BoundTarget.width;
        height = BoundTarget.height;
        return width && height;
    }

    Bound& DepthBound(IDirect3DDevice9* device)
    {
        if (BoundDepth.NeedsQuery())
        {
            IDirect3DSurface9* ds = nullptr;
            const HRESULT result = RealGetDepthStencilSurface
                ? RealGetDepthStencilSurface(device, &ds) : device->GetDepthStencilSurface(&ds);
            if (SUCCEEDED(result) || result == D3DERR_NOTFOUND)
                BoundDepth.Set(ds);
            else
                BoundDepth = {};
            if (ds)
                ds->Release();
        }
        return BoundDepth;
    }

    bool IsRenderSize(uint32_t width, uint32_t height)
    {
        return width == RenderWidth && height == RenderHeight;
    }

    // Binds a depth buffer past the hooks, and keeps track of it
    bool BindDepth(IDirect3DDevice9* device, IDirect3DSurface9* surface)
    {
        if (!RealSetDepthStencilSurface || FAILED(RealSetDepthStencilSurface(device, surface))) return false;
        // The two surfaces this helper swaps already have known sizes.
        BoundDepth = surface == FullDepth
            ? Bound{surface, DisplayWidth, DisplayHeight, true}
            : Bound{surface, RenderWidth, RenderHeight, true};
        return true;
    }

    // Pairs the scene's depth buffer with targets of its size, and the full size one with the others
    void MatchDepth(IDirect3DDevice9* device)
    {
        // Nothing made or bound while the device is being reset: FullDepth made or bound again then is alive at the Reset
        if (rage::grcDevice::IsDeviceLost())
            return;
        uint32_t rtWidth = 0, rtHeight = 0;
        if (!TargetSize(device, rtWidth, rtHeight))
            return;
        auto& ds = DepthBound(device);
        if (!ds.surface)
            return;

        if (ds.surface != FullDepth && IsRenderSize(ds.width, ds.height) && (rtWidth > ds.width || rtHeight > ds.height))
        {
            if (rtWidth > DisplayWidth || rtHeight > DisplayHeight) return;
            // INTZ is a texture format, a plain depth surface takes D24S8
            if (!FullDepth)
            {
                std::lock_guard lock(FullDepthMutex);
                if (!FullDepth)
                {
                    if (rage::grcDevice::IsDeviceLost() || PostFxPass::PassTargetCoolingDown(fullDepthFailedAt)) return;
                    IDirect3DSurface9* depth = nullptr;
                    if (FAILED(device->CreateDepthStencilSurface(DisplayWidth, DisplayHeight, D3DFMT_D24S8,
                        D3DMULTISAMPLE_NONE, 0, FALSE, &depth, nullptr)) || !depth)
                    {
                        fullDepthFailedAt = PostFxPass::PassTargetFailureTime();
                        LogOnce(5, "Full size depth unavailable, retrying in two seconds");
                        return;
                    }
                    FullDepth = depth;
                    fullDepthFailedAt = 0;
                    Log("full size depth %ux%u made on thread %lu", DisplayWidth, DisplayHeight, GetCurrentThreadId());
                }
            }
            // BindDepth also updates ds. Remember the original only if the
            // runtime accepted the replacement.
            auto* original = ds.surface;
            if (FullDepth && BindDepth(device, FullDepth))
            {
                SceneDepth = original;
                if (RenderScale::TraceDepth)
                    RenderScale::TraceDepth("full size depth in for the scene's", SceneDepth, BoundTarget.surface, 0);
            }
        }
        else if (ds.surface == FullDepth && IsRenderSize(rtWidth, rtHeight) && SceneDepth)
        {
            if (BindDepth(device, SceneDepth) && RenderScale::TraceDepth)
                RenderScale::TraceDepth("scene's depth back in for the full size one", SceneDepth, BoundTarget.surface, 0);
        }
    }

    HRESULT __stdcall SetRenderTarget(IDirect3DDevice9* device, DWORD index, IDirect3DSurface9* surface)
    {
        auto hr = RealSetRenderTarget(device, index, surface);
        if (index == 0 && SUCCEEDED(hr))
        {
            BoundTarget.Set(surface);
            if (bActive && surface)
                MatchDepth(device);
        }
        return hr;
    }

    HRESULT __stdcall SetDepthStencilSurface(IDirect3DDevice9* device, IDirect3DSurface9* surface)
    {
        auto hr = RealSetDepthStencilSurface(device, surface);
        if (SUCCEEDED(hr))
        {
            BoundDepth.Set(surface);
            if (bActive && surface)
                MatchDepth(device);
        }
        return hr;
    }

    // While the full size depth buffer stands in for the scene's, the scene's is the one bound for anyone who asks.
    // Whoever keeps what they got (the game's render target stack, a state saved by us or another plugin) then holds
    // the game's surface, never ours: one reference to FullDepth left after ReleaseOutput failed the next device reset
    // with D3DERR_INVALIDCALL (DD3D80).
    HRESULT __stdcall GetDepthStencilSurface(IDirect3DDevice9* device, IDirect3DSurface9** surface)
    {
        auto hr = RealGetDepthStencilSurface(device, surface);
        if (SUCCEEDED(hr) && surface && *surface && *surface == FullDepth)
        {
            (*surface)->Release();
            *surface = SceneDepth;
            // A resize can temporarily leave the private depth bound without
            // a known game counterpart. Never leak its reference into a state save.
            if (!*surface) return D3DERR_NOTFOUND;
            (*surface)->AddRef();
        }
        return hr;
    }

    // The game clears _BACK_ZBUFFER_ with the back buffer bound, where the full size depth buffer stands in for it:
    // both are cleared
    HRESULT __stdcall Clear(IDirect3DDevice9* device, DWORD count, const D3DRECT* rects, DWORD flags, D3DCOLOR color, float z, DWORD stencil)
    {
        auto hr = RealClear(device, count, rects, flags, color, z, stencil);
        auto depthFlags = flags & (D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL);
        if (depthFlags && RenderScale::TraceDepth)
            RenderScale::TraceDepth(count ? "clear of part of" : "clear of", DepthBound(device).surface, BoundTarget.surface, flags);
        if (SUCCEEDED(hr) && bActive && depthFlags && count == 0 && FullDepth && SceneDepth &&
            DepthBound(device).surface == FullDepth && SUCCEEDED(RealSetDepthStencilSurface(device, SceneDepth)))
        {
            RealClear(device, 0, nullptr, depthFlags, 0, z, stencil);
            if (RenderScale::TraceDepth)
                RenderScale::TraceDepth("clear passed on to the scene's depth", SceneDepth, BoundTarget.surface, depthFlags);
            if (FAILED(RealSetDepthStencilSurface(device, FullDepth))) BoundDepth = {};
        }
        return hr;
    }

    // A viewport or rectangle of the screen on a target of the render size is scaled to the target
    template <class T>
    void ScaleRect(T& x0, T& y0, T& x1, T& y1, uint32_t width, uint32_t height)
    {
        if (x0 == 0 && y0 == 0 && x1 == static_cast<T>(DisplayWidth) && y1 == static_cast<T>(DisplayHeight))
        {
            x1 = static_cast<T>(width);
            y1 = static_cast<T>(height);
            return;
        }
        auto sx = static_cast<double>(RenderWidth) / static_cast<double>(DisplayWidth);
        auto sy = static_cast<double>(RenderHeight) / static_cast<double>(DisplayHeight);
        x0 = static_cast<T>(std::clamp<double>(std::floor(x0 * sx), 0.0, width));
        y0 = static_cast<T>(std::clamp<double>(std::floor(y0 * sy), 0.0, height));
        x1 = static_cast<T>(std::clamp<double>(std::ceil(x1 * sx), 0.0, width));
        y1 = static_cast<T>(std::clamp<double>(std::ceil(y1 * sy), 0.0, height));
    }

    HRESULT __stdcall SetViewport(IDirect3DDevice9* device, const D3DVIEWPORT9* vp)
    {
        uint32_t width = 0, height = 0;
        if (bActive && vp && TargetSize(device, width, height) && IsRenderSize(width, height) &&
            (vp->X + vp->Width > width || vp->Y + vp->Height > height))
        {
            D3DVIEWPORT9 scaled = *vp;
            uint32_t x0 = vp->X, y0 = vp->Y, x1 = vp->X + vp->Width, y1 = vp->Y + vp->Height;
            ScaleRect(x0, y0, x1, y1, width, height);
            scaled.X = x0;
            scaled.Y = y0;
            scaled.Width = std::max(1u, x1 - x0);
            scaled.Height = std::max(1u, y1 - y0);
            return RealSetViewport(device, &scaled);
        }
        return RealSetViewport(device, vp);
    }

    HRESULT __stdcall SetScissorRect(IDirect3DDevice9* device, const RECT* rect)
    {
        uint32_t width = 0, height = 0;
        if (bActive && rect && TargetSize(device, width, height) && IsRenderSize(width, height) &&
            (static_cast<uint32_t>(std::max(0L, rect->right)) > width || static_cast<uint32_t>(std::max(0L, rect->bottom)) > height))
        {
            RECT scaled = *rect;
            ScaleRect(scaled.left, scaled.top, scaled.right, scaled.bottom, width, height);
            return RealSetScissorRect(device, &scaled);
        }
        return RealSetScissorRect(device, rect);
    }

    void InstallHooks()
    {
        auto device = RageDirect3DDevice9::GetRuntimeDevice();
        if (!device)
            return;
        auto vtable = *reinterpret_cast<void***>(device);
        if (vtable == HookedVTable)
            return;
        PatchVTable(vtable, SetRenderTargetIndex, RealSetRenderTarget, &SetRenderTarget);
        PatchVTable(vtable, SetDepthStencilSurfaceIndex, RealSetDepthStencilSurface, &SetDepthStencilSurface);
        PatchVTable(vtable, GetDepthStencilSurfaceIndex, RealGetDepthStencilSurface, &GetDepthStencilSurface);
        PatchVTable(vtable, ClearIndex, RealClear, &Clear);
        PatchVTable(vtable, SetViewportIndex, RealSetViewport, &SetViewport);
        PatchVTable(vtable, SetScissorRectIndex, RealSetScissorRect, &SetScissorRect);
        HookedVTable = vtable;
    }

    // ---------------------------------------------------------------------------------------------
    // Screen size constants

    SafetyHookInline shSetGlobalScreenSize{};

    // globalScreenSize = (width, height, 1 / width, 1 / height). Set for every entity drawn: the original is called
    // without SafetyHook's lock, which took some 2% of the render thread in a profile
    void __cdecl SetGlobalScreenSize(const float* size)
    {
        if (bActive && bInScene && size && size[0] == static_cast<float>(DisplayWidth) && size[1] == static_cast<float>(DisplayHeight))
        {
            float scaled[2] = { static_cast<float>(RenderWidth), static_cast<float>(RenderHeight) };
            shSetGlobalScreenSize.unsafe_ccall(scaled);
            return;
        }
        shSetGlobalScreenSize.unsafe_ccall(size);
    }

    void ApplyGlobalScreenSize(bool scene)
    {
        if (!shSetGlobalScreenSize)
            return;
        float size[2] = { static_cast<float>(scene ? RenderWidth : DisplayWidth), static_cast<float>(scene ? RenderHeight : DisplayHeight) };
        shSetGlobalScreenSize.unsafe_ccall(size);
    }

    // ---------------------------------------------------------------------------------------------

    // Reload may happen in the post pass, between the two timestamps.
    // Drain in-flight queries normally but keep them out of the next window.
    void DiscardTimings()
    {
        sceneWindow = {};
        rayBudget.ClearWindow();
        for (auto& t : timers)
            t.discard = true;
    }

    // [ANTIALIASING] DynamicResolution gates it; DynamicResolutionScale is the fraction of the max render size the
    // scene renders at (1 = the max). Read at startup and on Ctrl+Shift+F10; the size itself is applied between frames.
    void ReadSettings(CIniReader& iniReader)
    {
        const float limit = IniReload::ReadFinite(iniReader, "ANTIALIASING", "DynamicResolutionScale", 1.0f);
        const float minimum = IniReload::ReadFinite(iniReader, "ANTIALIASING", "DynamicResolutionMinimum", 0.7f);
        const int previousFps = targetFps;
        const float previousMs = configuredRayMs;
        targetFps = std::clamp(iniReader.ReadInteger("ANTIALIASING", "DynamicResolutionTargetFPS", 60), 0, 240);
        const float ms = iniReader.ReadFloat("REFLECTIONS", "RayTracedTargetMs", 0.f);
        configuredRayMs = ms == 0.f ? 0.f : std::isfinite(ms) ? std::clamp(ms, 0.25f, 30.f) : 3.f;
        // Reloading an unrelated option must not immediately increase the
        // render size or undo the effect budget learned on a busy scene.
        resolution.Configure(minimum, limit, targetFps > 0 && previousFps == targetFps);
        if (previousFps != targetFps || previousMs != configuredRayMs)
            rayBudget.Reset(targetFps);
        rayTimingRequested = false;
        DiscardTimings();
    }

    bool DynamicRequested()
    {
        static auto pref = FusionFixSettings.GetRef("PREF_DYNAMIC_RESOLUTION");
        return pref && pref->get() != 0;
    }

    void DisableTimers()
    {
        timerUnsupported = true;
        resolution.scale = resolution.limit;
        DiscardTimings();
        LogOnce(11, "GPU timestamps unavailable, disabling automatic budgets until device reset");
    }

    // Sample the scene through the upscale, before presentation. Never flush to obtain a timestamp.
    void StartTimer()
    {
        if ((!bDynamic && !adaptiveEffects && !rayTimingRequested) || !targetFps || timerUnsupported || timing || rayDebugView ||
            GetTickCount64() < resumeTimingsAt) return;
        auto device = RageDirect3DDevice9::GetRuntimeDevice();
        if (!device) return;
        timerSlot = (timerSlot + 1) % std::size(timers);
        auto& t = timers[timerSlot];
        if (t.pending)
        {
            UINT64 hz{}, begin{}, end{};
            const HRESULT stop = t.stop->GetData(&end, sizeof(end), 0);
            if (stop == S_FALSE) return;
            if (FAILED(stop)) return DisableTimers();
            if (!t.discard)
            {
                const HRESULT start = t.start->GetData(&begin, sizeof(begin), 0);
                const HRESULT frequency = t.freq->GetData(&hz, sizeof(hz), 0);
                if (FAILED(start) || FAILED(frequency)) return DisableTimers();
                if (start == S_FALSE || frequency == S_FALSE) return;
            }
            t.pending = false;
            if (hz && end > begin)
            {
                const double ms = double(end - begin) * 1000.0 / double(hz);
                if (ms > 0.1 && ms < 150.0)
                {
                    sceneWindow.Add(ms);
                    rayBudget.gpu.Add(t.dxrUs * 0.001);
                }
            }
        }
        if ((!t.start && FAILED(device->CreateQuery(D3DQUERYTYPE_TIMESTAMP, &t.start))) ||
            (!t.stop && FAILED(device->CreateQuery(D3DQUERYTYPE_TIMESTAMP, &t.stop))) ||
            (!t.freq && FAILED(device->CreateQuery(D3DQUERYTYPE_TIMESTAMPFREQ, &t.freq))))
            return DisableTimers();
        t.discard = false;
        timing = SUCCEEDED(t.freq->Issue(D3DISSUE_END)) && SUCCEEDED(t.start->Issue(D3DISSUE_END));
        if (!timing) DisableTimers();
    }

    void HoldRetiredUntilReset()
    {
        retirement = Retirement::Failed;
        LogOnce(10, "Dynamic resolution retirement query failed, holding old targets until reset");
    }

    // Prepare all replacements before changing any live target. Only one retired set may be outstanding.
    void ResizeSceneTargets(uint32_t w, uint32_t h)
    {
        auto device = RageDirect3DDevice9::GetRuntimeDevice();
        if (!device || !RenderScale::OnDynamicResize || retirement != Retirement::Idle || rage::grcDevice::IsDeviceLost()) return;
        const auto now = GetTickCount64();
        auto failed = [&](const char* stage, std::string_view name, HRESULT hr)
        {
            // The live scene is unchanged. Keep measuring it for the effect
            // and ray budgets even if a resize repeatedly fails.
            retryResizeAt = now + 1500;
            if (now < nextResizeWarning) return;
            nextResizeWarning = now + 10000;
            Log("dynamic: keeping %ux%u, resize to %ux%u failed at %s (%.*s, 0x%08lX)",
                RenderWidth, RenderHeight, w, h, stage, static_cast<int>(name.size()), name.data(), static_cast<unsigned long>(hr));
        };
        struct Replacement
        {
            std::string_view name;
            rage::grcRenderTargetPC* rt{};
            D3DSURFACE_DESC desc{};
            bool replacesDepth{};
            IDirect3DTexture9* texture{};
            IDirect3DSurface9* surface{};
            ~Replacement()
            {
                if (surface) surface->Release();
                if (texture) texture->Release();
            }
        };
        Replacement batch[std::size(ScaledTargets)]{};
        size_t count = 0;
        // Check the entire set before spending VRAM on any replacements.
        for (auto name : ScaledTargets)
        {
            auto rt = rage::grcTextureFactoryPC::GetRTByName(name);
            if (!rt && name == "_DEFERRED_GBUFFER_1_COPY") continue;
            if (!rt || (!rt->mD3DTexture && !rt->mD3DSurface))
                return failed("target lookup", name, D3DERR_NOTFOUND);
            if (!IsRenderSize(rt->mWidth, rt->mHeight))
                return failed("target size", name, D3DERR_INVALIDCALL);
            bool duplicate = false;
            for (size_t j = 0; j < count; ++j) duplicate |= batch[j].rt == rt;
            if (duplicate) continue;
            auto& item = batch[count++];
            item.name = name;
            item.rt = rt;
            auto& d = item.desc;
            const HRESULT hr = rt->mD3DTexture ? rt->mD3DTexture->GetLevelDesc(0, &d) : rt->mD3DSurface->GetDesc(&d);
            if (FAILED(hr)) return failed("descriptor", name, hr);
            if (!IsRenderSize(d.Width, d.Height) || (!rt->mD3DTexture && !(d.Usage & D3DUSAGE_DEPTHSTENCIL)))
                return failed("descriptor mismatch", name, D3DERR_INVALIDCALL);
            item.replacesDepth = SceneDepth && rt->mD3DSurface == SceneDepth;
            if (SceneDepth && rt->mD3DTexture && !rt->mD3DSurface && (d.Usage & D3DUSAGE_DEPTHSTENCIL))
            {
                IDirect3DSurface9* level = nullptr;
                const HRESULT levelHr = rt->mD3DTexture->GetSurfaceLevel(0, &level);
                if (FAILED(levelHr) || !level) return failed("depth alias", name, FAILED(levelHr) ? levelHr : E_FAIL);
                item.replacesDepth = level == SceneDepth;
                level->Release();
            }
        }
        // Reissue the same query only after its previous batch completed.
        if (!retiredFence)
        {
            const HRESULT hr = device->CreateQuery(D3DQUERYTYPE_EVENT, &retiredFence);
            if (FAILED(hr) || !retiredFence)
            {
                retiredFence = nullptr;
                return failed("CreateQuery", "event", FAILED(hr) ? hr : E_FAIL);
            }
        }
        for (size_t j = 0; j < count; ++j)
        {
            auto& item = batch[j];
            const auto& d = item.desc;
            HRESULT hr;
            if (item.rt->mD3DTexture)
            {
                hr = device->CreateTexture(w, h, 1, d.Usage, d.Format, D3DPOOL_DEFAULT, &item.texture, nullptr);
                if (FAILED(hr) || !item.texture) return failed("CreateTexture", item.name, FAILED(hr) ? hr : E_FAIL);
                hr = item.texture->GetSurfaceLevel(0, &item.surface);
            }
            else
                hr = device->CreateDepthStencilSurface(w, h, d.Format, d.MultiSampleType, d.MultiSampleQuality,
                    FALSE, &item.surface, nullptr);
            if (FAILED(hr) || !item.surface) return failed("surface", item.name, FAILED(hr) ? hr : E_FAIL);
        }
        if (rage::grcDevice::IsDeviceLost()) return;
        retryResizeAt = 0;
        resumeTimingsAt = GetTickCount64() + 1500;
        DiscardTimings();
        IDirect3DSurface9* resizedDepth = nullptr;
        for (size_t j = 0; j < count; ++j)
        {
            auto& item = batch[j];
            auto rt = item.rt;
            if (item.replacesDepth)
                resizedDepth = item.surface;
            if (item.texture)
            {
                retiredTargets[j] = rt->mD3DTexture;
                rt->mD3DTexture = item.texture;
                item.texture = nullptr;
                if (rt->mD3DSurface) rt->mD3DSurface = item.surface;
            }
            else
            {
                retiredTargets[j] = rt->mD3DSurface;
                rt->mD3DSurface = item.surface;
                item.surface = nullptr;
            }
            rt->mWidth = static_cast<uint16_t>(w);
            rt->mHeight = static_cast<uint16_t>(h);
        }
        BoundTarget = {};
        RenderWidth = w;
        RenderHeight = h;
        // FullDepth may still be bound while the game saves its next targets.
        // Keep only an exact match from this batch, never the retired pointer.
        SceneDepth = resizedDepth;
        BoundDepth = {};
        ApplyGlobalScreenSize(bInScene);
        retirement = Retirement::Scene;
        RenderScale::OnDynamicResize(w, h, retiredCopies);
        if (FAILED(retiredFence->Issue(D3DISSUE_END)))
            HoldRetiredUntilReset();
        Log("dynamic: render size %ux%u (max %ux%u)", w, h, MaxRenderWidth, MaxRenderHeight);
    }

    void RestoreScene()
    {
        if (SwappedRT)
        {
            SwappedRT->mD3DTexture = SceneTexture;
            SwappedRT->mD3DSurface = SceneSurface;
            SwappedRT->mWidth = static_cast<uint16_t>(RenderWidth);
            SwappedRT->mHeight = static_cast<uint16_t>(RenderHeight);
            SwappedRT = nullptr;
        }
        if (SceneLevel)
            SceneLevel->Release();
        SceneLevel = nullptr;
    }

    void ReleaseOutput()
    {
        RestoreScene();
        PostOutput.Release();
        CollectRetired([](IDirect3DResource9*) { return true; });
        if (retiredFence) retiredFence->Release();
        retiredFence = nullptr;
        for (auto& t : timers) t.Release();
        timerUnsupported = timing = bDynamic = false;
        rayBudget.Reset(targetFps);
        rayTimingRequested = rayDebugView = false;
        // Applying the old fraction to a new quality would immediately
        // resize the new scene again before collecting any GPU timings.
        resolution.Reset();
        sceneWindow = {};
        resumeTimingsAt = retryResizeAt = nextResizeWarning = 0;
        {
            std::lock_guard lock(FullDepthMutex);
            if (FullDepth)
                FullDepth->Release();
            FullDepth = nullptr;
            fullDepthFailedAt = 0;
        }
        SceneDepth = nullptr;
        BoundTarget = {};
        BoundDepth = {};
        bInPost = false;
        bInScene = false;
        // The targets are created again, at the scale of the moment
        bActive = false;
        bScaleDecided = false;
        fRequestedScale = 0.0f;
    }

    // The frame is over: FullScreenCopy is the scene's target again
    void EndFrame()
    {
        if (bInScene)
        {
            // A scene without post processing
            bInScene = false;
            ApplyGlobalScreenSize(false);
        }
        if (!bInPost)
            return;
        RestoreScene();
        bInPost = false;
    }
}

export namespace RenderScale
{
    // The scene renders at the render size this session
    bool IsActive()
    {
        return bActive;
    }

    float GetScale()
    {
        return bActive ? static_cast<float>(RenderWidth) / static_cast<float>(DisplayWidth) : 1.0f;
    }

    // Use the same anchors that sized the game targets. At the maximum
    // resolution the selected profile is exact even after pixel rounding.
    float QualityValue(const float (&values)[3])
    {
        if (!bActive || !MaxRenderWidth) return values[0];
        const float scale = fScale * (float(RenderWidth) / float(MaxRenderWidth));
        const int high = scale >= QualityScales[2] ? 0 : 1;
        const float upper = QualityScales[high + 1], lower = QualityScales[high + 2];
        const float t = std::clamp((scale - lower) / (upper - lower), 0.0f, 1.0f);
        return std::lerp(values[high + 1], values[high], t);
    }

    // DLAA or FSR is the antialiasing and its upscaler is there or still starting: the scene is jittered for it
    bool IsUpscalerAntialiasing()
    {
        static auto antialiasing = FusionFixSettings.GetRef("PREF_ANTIALIASING");
        if (!antialiasing)
            return false;
        auto mode = antialiasing->get();
        if (mode != FusionFixSettings.AntialiasingText.eDLAA && mode != FusionFixSettings.AntialiasingText.eFSR)
            return false;
        auto backend = mode == FusionFixSettings.AntialiasingText.eDLAA ? Upscaler::Backend::DLSS : Upscaler::Backend::FSR;
        return Upscaler::MayBeAvailable(backend);
    }

    uint32_t GetRenderWidth() { return bActive ? RenderWidth : 0; }
    uint32_t GetRenderHeight() { return bActive ? RenderHeight : 0; }
    uint32_t GetDisplayWidth() { return bActive ? DisplayWidth : 0; }
    uint32_t GetDisplayHeight() { return bActive ? DisplayHeight : 0; }

    // Dynamic resolution: on, and the largest render size of the session (the quality's), which the upscaler's inputs
    // are shared at while the frame renders at GetRenderWidth/Height
    bool IsDynamic()
    {
        // Evaluate can precede the first end-of-frame controller update.
        return bActive && RenderScene::ResolutionBudget::NeedsDynamicInputs(DynamicRequested(),
            RenderWidth, RenderHeight, MaxRenderWidth, MaxRenderHeight);
    }
    float EffectPressure() { return resolution.effectPressure; }
    float RayTargetMs(bool enabled, bool debugView = false)
    {
        // The first diagnostic frame may already have a timestamp open.
        // Close it normally but freeze automatic quality at the last game
        // settings until an ordinary scene can be measured again.
        const bool automatic = enabled && !configuredRayMs && targetFps && !timerUnsupported;
        if ((debugView && !rayDebugView) || automatic != rayTimingRequested)
            DiscardTimings();
        rayDebugView = debugView;
        rayTimingRequested = automatic;
        return rayTimingRequested ? rayBudget.targetMs : configuredRayMs > 0.f ? configuredRayMs : 3.f;
    }
    uint32_t GetMaxRenderWidth() { return bActive ? MaxRenderWidth : 0; }
    uint32_t GetMaxRenderHeight() { return bActive ? MaxRenderHeight : 0; }

    // Render thread, between frames: the scene's targets to the dynamic render size when it changed. Only with FSR
    // (DLSS is created for one size); without it, or turned off, the targets go back to the max.
    void UpdateDynamic(bool scaleChanging)
    {
        if (bInPost || rage::grcDevice::IsDeviceLost() || Upscaler::IsDxvkDeviceLost())
            return;
        const auto dxrUs = Upscaler::RayGpuUs.exchange(0);
        // A temporary local resolve and an imported upscaler have different
        // costs. Keep the learned settings but measure the new path afresh.
        if (Upscaler::ConsumeSceneTimingInterruption())
            DiscardTimings();
        if (timing)
        {
            auto& t = timers[timerSlot];
            t.dxrUs = dxrUs;
            t.pending = SUCCEEDED(t.stop->Issue(D3DISSUE_END));
            if (!t.pending) DisableTimers();
            timing = false;
        }
        // The 1.5 s delay limits resolution changes, not GPU reclamation.
        // Never poll an unissued query, even after reloading the settings.
        if (retirement == Retirement::Scene)
        {
            const HRESULT result = retiredFence->GetData(nullptr, 0, 0);
            if (result == S_OK) retirement = Retirement::Copies;
            else if (FAILED(result)) HoldRetiredUntilReset();
        }
        // The game event alone cannot establish completion on a separate bridge queue.
        if (retirement == Retirement::Copies)
            CollectRetired(Upscaler::TargetCopiesComplete);
        // A device reset will recreate the entire scene at the new quality.
        // Do not resize the old scene first, even when leaving dynamic FSR.
        if (scaleChanging) return;
        static auto adaptive = FusionFixSettings.GetRef("PREF_EFFECT_BUDGET");
        adaptiveEffects = adaptive && adaptive->get() && targetFps && !timerUnsupported;
        if (!adaptiveEffects) resolution.effectPressure = 0;
        const bool adjustRays = rayTimingRequested && !timerUnsupported;
        if (!adjustRays)
            rayBudget.ClearWindow();
        if (!bActive && !adaptiveEffects && !adjustRays) { DiscardTimings(); return; }
        const auto now = GetTickCount64();
        if (now < resumeTimingsAt) return;
        const bool canResize = retirement == Retirement::Idle && now >= retryResizeAt;
        const bool retirementFailed = retirement == Retirement::Failed;
        static auto antialiasing = FusionFixSettings.GetRef("PREF_ANTIALIASING");
        bool fsr = antialiasing && antialiasing->get() == FusionFixSettings.AntialiasingText.eFSR &&
            Upscaler::MayBeAvailable(Upscaler::Backend::FSR);
        bDynamic = bActive && fsr && DynamicRequested();
        if (!bDynamic && !adaptiveEffects && !adjustRays) DiscardTimings();
        if (targetFps && sceneWindow.samples >= 30)
        {
            // Spend effect quality first. Restore resolution before increasing ray counts.
            const double sceneMs = sceneWindow.Trimmed();
            const double ratio = sceneMs * targetFps / 1000.0;
            if (adjustRays)
            {
                const auto dxr = rayBudget.gpu;
                rayBudget.Update(targetFps, sceneMs, !resolution.effectPressure && (!bDynamic || retirementFailed || resolution.scale >= resolution.limit));
                static unsigned windows = 0;
                if (++windows % 10 == 1)
                    Log("DXR auto scene %.2f ms, DXR %.2f ms (%u/%u samples), target %.2f ms at %d FPS",
                        sceneMs, dxr.Trimmed(), dxr.samples, sceneWindow.samples, rayBudget.targetMs, targetFps);
            }
            resolution.Update(ratio, adaptiveEffects, bDynamic && !retirementFailed, canResize);
            sceneWindow = {};
        }
        if (!bActive || !canResize) return;
        uint32_t w = MaxRenderWidth, h = MaxRenderHeight;
        if (!w || !h) return;
        if (bDynamic)
        {
            w = std::max(1u, static_cast<uint32_t>(std::lround(static_cast<double>(MaxRenderWidth) * resolution.scale)));
            h = std::max(1u, static_cast<uint32_t>(std::lround(static_cast<double>(MaxRenderHeight) * resolution.scale)));
        }
        if (w == RenderWidth && h == RenderHeight)
            return;
        ResizeSceneTargets(w, h);
    }

    // Render thread, at the G-buffer pass of the main scene
    void BeginScene()
    {
        if (bInScene) return;
        StartTimer();
        if (!bActive) return;
        bInScene = true;
        ApplyGlobalScreenSize(true);
    }

    // A size of the screen as the scene renders it, also while the targets are being created again
    uint32_t ToRenderWidth(uint32_t width)
    {
        DecideScale();
        bool screen = rage::grcDevice::ms_nActiveWidth && width == static_cast<uint32_t>(*rage::grcDevice::ms_nActiveWidth);
        return screen && bActive ? RenderWidth : (fScale < 1.0f && screen ? Scaled(width) : width);
    }

    uint32_t ToRenderHeight(uint32_t height)
    {
        DecideScale();
        bool screen = rage::grcDevice::ms_nActiveHeight && height == static_cast<uint32_t>(*rage::grcDevice::ms_nActiveHeight);
        return screen && bActive ? RenderHeight : (fScale < 1.0f && screen ? Scaled(height) : height);
    }

    // Borrowed until EndFrame restores the game's FullScreenCopy.
    struct PostTargets
    {
        IDirect3DTexture9* scene;
        IDirect3DSurface9* sceneSurface;
        IDirect3DTexture9* output;
        IDirect3DSurface9* outputSurface;
    };

    bool BeginPost(IDirect3DDevice9* device, PostTargets& targets)
    {
        if (!device || !bActive || bInPost || rage::grcDevice::IsDeviceLost() || Upscaler::IsDxvkDeviceLost())
            return false;
        auto rt = rage::grcTextureFactoryPC::GetRTByName("FullScreenCopy");
        if (!rt || !rt->mD3DTexture)
        {
            LogOnce(0, "post: FullScreenCopy has no texture");
            return false;
        }
        D3DSURFACE_DESC desc{};
        if (FAILED(rt->mD3DTexture->GetLevelDesc(0, &desc)) || !IsRenderSize(desc.Width, desc.Height))
        {
            LogOnce(1, "post: FullScreenCopy is not at the render size");
            return false;
        }

        // The display size is fixed until reset. Never replace a live output
        // while the game or an asynchronous helper copy can still use it.
        if (PostOutput && !PostOutput.Matches(DisplayWidth, DisplayHeight, desc.Format))
        {
            LogOnce(3, "post: FullScreenCopy format changed before reset");
            return false;
        }
        if (!PostOutput)
        {
            if (!PostOutput.Ensure(device, DisplayWidth, DisplayHeight, desc.Format))
            {
                LogOnce(2, "post: the full size texture or surface could not be created");
                return false;
            }
            Log("post: FullScreenCopy is %ux%u from the post processing on (mD3DSurface %s)", DisplayWidth, DisplayHeight, rt->mD3DSurface ? "set" : "empty");
        }

        if (FAILED(rt->mD3DTexture->GetSurfaceLevel(0, &SceneLevel)) || !SceneLevel)
            return false;
        SceneTexture = rt->mD3DTexture;
        SceneSurface = rt->mD3DSurface;
        rt->mD3DTexture = PostOutput.texture;
        if (rt->mD3DSurface)
            rt->mD3DSurface = PostOutput.surface;
        rt->mWidth = static_cast<uint16_t>(DisplayWidth);
        rt->mHeight = static_cast<uint16_t>(DisplayHeight);
        SwappedRT = rt;
        bInPost = true;
        bInScene = false;
        ApplyGlobalScreenSize(false);

        // The full size depth buffer only exists once the device hooks made it, and starts the post processing empty.
        // The hooked functions are the D3D9 runtime's own: they take the real device, not the game's wrapper that
        // grcDevice hands out.
        auto realDevice = RageDirect3DDevice9::GetRuntimeDevice();
        if (FullDepth && RealSetDepthStencilSurface && RealGetDepthStencilSurface && RealClear && realDevice)
        {
            IDirect3DSurface9* oldDepth = nullptr;
            const auto saved = RealGetDepthStencilSurface(realDevice, &oldDepth);
            if ((SUCCEEDED(saved) || saved == D3DERR_NOTFOUND) && SUCCEEDED(RealSetDepthStencilSurface(realDevice, FullDepth)))
            {
                RealClear(realDevice, 0, nullptr, D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0, 1.0f, 0);
                if (FAILED(RealSetDepthStencilSurface(realDevice, oldDepth))) BoundDepth = {};
            }
            if (oldDepth)
                oldDepth->Release();
        }

        targets = { SceneTexture, SceneLevel, PostOutput.texture, PostOutput.surface };
        return true;
    }

    // The downsample has not bound FullScreenCopy yet. On a failed
    // stretch, keep this frame's scene instead of displaying stale output.
    void AbortPost()
    {
        if (!bInPost) return;
        RestoreScene();
        bInPost = false;
        bInScene = true;
        ApplyGlobalScreenSize(true);
        LogOnce(4, "post: upscale and stretch failed, keeping the render-size scene");
    }

    bool IsInPost()
    {
        return bInPost;
    }
}

class RenderScaleModule
{
public:
    RenderScaleModule()
    {
        rage::grcTextureFactoryPC::CreateRTSize = &CreateRTSize;

        FusionFix::onInitEventAsync() += []()
        {
            CIniReader iniReader("");
            ReadSettings(iniReader);
            IniReload::Add(ReadSettings);

            // globalScreenSize = (w, h, 1/w, 1/h) from the screen size, once a frame
            auto pattern = hook::pattern("8B 4C 24 04 F3 0F 10 05 ? ? ? ? F3 0F 10 09 0F 2E C1 9F F6 C4 44 7A 12 F3 0F 10 05 ? ? ? ? 0F 2E 41 04 9F F6 C4 44 7B ? F3 0F 11 0D");
            if (!pattern.empty())
                shSetGlobalScreenSize = safetyhook::create_inline(pattern.get_first(0), SetGlobalScreenSize);
            Log("globalScreenSize hook %s", shSetGlobalScreenSize ? "installed" : "NOT FOUND");

            // The lights' deferredLightScreenSize = (0, 0, 1/w, 1/h), set right before this call
            pattern = hook::pattern("8D 44 24 10 50 FF 35 ? ? ? ? C7 44 24 18 00 00 00 00 C7 44 24 1C 00 00 00 00 F3 0F 11 44 24 24 E8");
            if (!pattern.empty())
            {
                static auto LightScreenSizeHook = safetyhook::create_mid(pattern.get_first(33), [](SafetyHookContext& regs)
                {
                    if (!bActive || !bInScene)
                        return;
                    auto size = *reinterpret_cast<float**>(regs.esp + 4);
                    if (size[2] > 0.0f && std::abs(1.0f / size[2] - static_cast<float>(DisplayWidth)) < 0.5f)
                        size[2] = 1.0f / static_cast<float>(RenderWidth);
                    if (size[3] > 0.0f && std::abs(1.0f / size[3] - static_cast<float>(DisplayHeight)) < 0.5f)
                        size[3] = 1.0f / static_cast<float>(RenderHeight);
                });
            }
            Log("deferredLightScreenSize hook %s", pattern.empty() ? "NOT FOUND" : "installed");

            FusionFix::onAfterEndScene() += []()
            {
                InstallHooks();
                EndFrame();
                const float desired = bScaleDecided ? DesiredScale() : fScale;
                const bool scaleChanging = desired != fScale;
                RenderScale::UpdateDynamic(scaleChanging);
                if (scaleChanging && desired != fRequestedScale)
                {
                    Log("render scale %.3f -> %.3f: resetting the device", fScale, desired);
                    fRequestedScale = desired;
                    DisplayMode::RequestReset();
                }
            };

            FusionFix::onBeforeReset() += []()
            {
                ReleaseOutput();
            };
        };
    }
} RenderScaleModule;
