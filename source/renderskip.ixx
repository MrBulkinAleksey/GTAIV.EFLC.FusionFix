module;

#include <common.hxx>
#include "FusionLog.hpp"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <format>
#include <string>
#include <vector>

export module renderskip;

import common;
import comvars;
import temporal;
import vtablepatch;
import inireload;
import coronas;

// Passes of the game left out on the GPU, by the target they draw into. grcTextureFactoryPC::LockRenderTarget and
// UnlockRenderTarget (its vtable slots 15 and 16, index 0) say which target the game draws into; the device's draws,
// clears and copies (its vtable) are dropped while a target is locked whose pass is to be left out. In a profile at
// night on an integrated GPU, the frame took some 39 GPU milliseconds and these passes:
//  - SunShadowsAtNight = 0: the sun's cascades (CASCADE_TARGET_R32, CASCADE_ATLAS, some 7.5 ms) are not drawn from
//    22:00 to 05:00, when the moon casts no shadows to see. Their casters go; the game clears only the depth of
//    CASCADE_TARGET_R32 and none of the atlas, so its colour is cleared here to 1.0 (nothing in the light's way) and
//    the game's own draw puts that into the atlas: no shadows, instead of the last ones of the day.
//  - ReflectionsHalfRate = 1: the water's reflection and the reflection map (WATER_REFLECTION_COLOUR,
//    REFLECTION_MAP_COLOUR, some 2.3 ms with what is drawn into them) are drawn every other frame; in between their
//    targets keep the last one, nothing drawn, cleared or resolved into them. They are drawn every frame while the
//    camera turns or moves fast, where one frame behind would show.
//  - WaterReflectionWhenSeen = 1: the water's reflection is left out altogether while no water was seen on screen. An
//    occlusion query goes around each of the game's water draws outside the reflections' own passes (postfx's water
//    hook); the game draws the reflection whenever water is near, behind the houses or the camera too: 3.5 ms of the
//    render thread's CPU in the city with 300-450 buildings in it. The answer is a frame or two old, so the first
//    frames with water seen again show the reflection last drawn; with none known for 4 frames it is drawn.
// The lamps' shadow maps (SHADOW_MAP_COLOUR_POINT, some 3.8 ms at night) can't be left out so: the game hands its tiles
// to other lamps from one frame to the next, and a tile kept from the frame before lit a lamp with another's shadow.
//  - FarCascadesHalfRate = 1: by day the two far cascades of the four, three in four of the cascades' draws, take turns:
//    the third is drawn in one frame, the fourth in the next, while the camera keeps still since that cascade was drawn
//    (turned under half a degree, moved under 30 cm). Each cascade is drawn into CASCADE_TARGET_R32 (cleared, its
//    casters drawn) and put into its quarter of CASCADE_ATLAS by one draw, nearest first; left out, both go and its
//    quarter keeps the frame before. The game fits the cascades to the view anew each frame, turning them with the
//    camera's heading, so a cascade is left out only while the one kept can be matched to this frame's fit (FoldCascade):
//    in practice while the camera keeps still, where the game still moves the fit by a few texels a frame.
//  - CascadeMatrixTrace = 1: once, some 20 s in, 300 passes of the cascades' matrix, scales and offsets to the log.
//  - RenderSkipTrace = 1: once, a little after the world is in, two frames of locks, clears, viewports, draws and
//    copies to GTAIV.EFLC.FusionFix.RenderSkip.log, to tell how the game draws its passes.
// The slots are taken over as the other hooks of them do, each passing on to what was there before.
export namespace RenderSkip
{
    bool bCascadesAtNight = true;
    bool bReflectionsHalfRate = true;
    bool bWaterReflectionWhenSeen = true;
    bool bFarCascadesHalfRate = true;
    bool bMidCascadeHalfRate = false;
    bool bCascadesIntoAtlas = false;
    bool bTrace = false;
    // SunShadowsMinElevation: degrees of the sun above the horizon below which its cascades are left out, by the sky's
    // SunDirection; below -90 (or before the sky has been drawn) by the clock instead, from 22:00 to 05:00
    float fSunLowBelow = 8.0f;

    float SunElevation();   // degrees, NaN while the sky has given none
    bool SunIsLow();        // the sun's shadows are too faint to draw
    bool SunShadowsDrawn(); // the game drew the sun's cascades in the last few frames, which it does only outside, and they
                            // weren't left out for a low sun
    bool SunShadowsDrawnByDay(); // and the sun is up: not the moon's cascades drawn with SunShadowsAtNight
    // Render thread: the name of the target the game has locked (index 0, innermost), "" with none locked, nullptr while
    // the lock hooks are not in place (everything above off at startup)
    const char* CurrentTarget();
    // Render thread: how many locks of target index 0 there have been, to tell one lock of a target from the next
    uint32_t LockCount();
    // Render thread: how many device viewports have been set, to tell one face of a lamp's shadow map from the next
    uint32_t ViewportCount();
    // Render thread: how many device draws (indexed or not, from buffers or user memory, dropped or not) there have been
    uint32_t DrawCount();
    // Render thread: the pass being drawn now is left out, its draws dropped (whatever else of it goes through)
    bool DropsDraws();
    // Render thread, around the game's water draws: an occlusion query of the water seen, outside the reflections' passes
    void BeginWaterQuery();
    void EndWaterQuery();
    // The water's pixels seen by the latest query answered (a frame or few old), -1 while none is known
    int64_t WaterPixelsSeen();
    bool ShouldCaptureWater();
    bool CopyReadback(IDirect3DDevice9*, IDirect3DSurface9*, IDirect3DSurface9*);
    // Render thread: called before each device draw that is not dropped (carmirrors.ixx's frame capture); set once at init
    void (*pDrawObserver)(IDirect3DDevice9* device, D3DPRIMITIVETYPE type, UINT primitives) = nullptr;
    bool (*pWatchTextureWrites)() = nullptr;
    void (*pTextureWritten)(IDirect3DBaseTexture9*) = nullptr;
    // Set only while a producer submits a known instance batch.
    thread_local void (*pFirstBatchDraw)(IDirect3DDevice9*) = nullptr;
    thread_local void (*pInstanceDraw)(IDirect3DDevice9*,INT,UINT,UINT,UINT,UINT) = nullptr;
    void (*pBufferedSpriteObserver)(IDirect3DDevice9*, INT, UINT, UINT, UINT) = nullptr;
    // User-memory draws only. The pointers expire when the original draw returns.
    void (*pSpriteObserver)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT, UINT, const void*, D3DFORMAT, const void*, UINT) = nullptr;
    // A ticker spans a batch. A vehicle or signal lens is armed by the draw observer for one draw.
    IDirect3DSurface9* (*pReflectionHistory)(bool lens) = nullptr;
    IDirect3DSurface9* (*pVehicleGlassHistory)(IDirect3DDevice9*) = nullptr;
    bool bSkipRage3D = false;
    IDirect3DSurface9* (*pCameraTarget)(IDirect3DDevice9*, bool effects) = nullptr;
    thread_local IDirect3DSurface9* decalTarget = nullptr;
    thread_local bool cameraAlbedo = false;
    thread_local IDirect3DSurface9* effectTarget = nullptr;
    uint32_t decalReplays = 0, effectReplays = 0, albedoReplays = 0;
    bool effectReplayFailed = false;
    thread_local IDirect3DSurface9* glassHistory = nullptr;
    thread_local IDirect3DSurface9* lensHistory = nullptr;
    uint32_t glassReplays = 0, lensReplays = 0, signalReplays = 0, sirenReplays = 0;
    thread_local IDirect3DSurface9* tickerHistory = nullptr;
    uint32_t tickerReplays = 0;
    // One-shot callback armed by the material inspector for the draw just observed.
    void (*pAfterDraw)(HRESULT result) = nullptr;
    // Render thread: called as the water's reflection target is unlocked, before the game resolves it, with whether its
    // draws were left out (Water Far Layer's composite); set once at init
    void (*pBeforeWaterUnlock)(bool leftOut) = nullptr;
    void (*pBeforeEnvironmentUnlock)(IDirect3DTexture9*, const float (*)[4]) = nullptr;
    // Render thread: returns true when an independent DX12 camera owns the frame
    // and can skip the shadow and reflection passes except for an optional sky capture.
    // Armed only inside the main view's local light loop.
    thread_local bool (*pSkipLightVolume)() = nullptr;
    bool (*pSkipIndependentPasses)() = nullptr;
    bool (*pKeepCameraEnvironment)() = nullptr;
}

namespace RenderSkip
{
    constexpr uint8_t NightFrom = 22, NightTo = 5;
    constexpr float TurnCos = 0.99966f;     // 1.5 degrees
    constexpr float MoveSquared = 1.0f;     // metres

    enum Kind : uint8_t { None, CascadeTarget, CascadeAtlas, WaterReflection, ReflectionMap, LampShadow, DeferredGbuffer, Kinds };
    constexpr const char* KindNames[Kinds] = { "other", "cascades", "cascade atlas", "water reflection", "reflection map", "lamp shadows", "deferred gbuffer" };

    // A pass drawn every other frame: the scene frame it was decided for, and where the camera was when it was drawn
    struct HalfRate
    {
        uint32_t decided = ~0u, drawn = ~0u;
        bool skip = false;
        float position[3]{}, forward[3]{};
        uint32_t skipped = 0, kept = 0;
    };
    HalfRate halfRates[Kinds];

    float* pCamera = nullptr;               // CE 0x128e340, the game camera's position, where it looks 8 floats before

    bool CameraMovedSince(const float* position, const float* lastForward, float moveSquared, float turnCos)
    {
        if (!pCamera)
            return true;
        const float* forward = pCamera - 8;
        float dx = pCamera[0] - position[0], dy = pCamera[1] - position[1], dz = pCamera[2] - position[2];
        float length = std::sqrt(forward[0] * forward[0] + forward[1] * forward[1] + forward[2] * forward[2]);
        if (!(length > 0.5f))
            return true;
        float facing = (forward[0] * lastForward[0] + forward[1] * lastForward[1] + forward[2] * lastForward[2]) / length;
        return dx * dx + dy * dy + dz * dz > moveSquared || facing < turnCos;
    }

    void KeepCamera(float* position, float* lastForward)
    {
        if (!pCamera)
            return;
        const float* forward = pCamera - 8;
        float length = std::sqrt(forward[0] * forward[0] + forward[1] * forward[1] + forward[2] * forward[2]);
        for (int i = 0; i < 3; i++)
        {
            position[i] = pCamera[i];
            lastForward[i] = length > 0.0f ? forward[i] / length : 0.0f;
        }
    }

    // The water seen: the queries of the last few frames, up to 4 water draws in each
    constexpr int WaterQueryFrames = 4, WaterQueriesPerFrame = 4;
    constexpr uint32_t WaterAnswerMaxAge = 4;
    struct WaterQueries
    {
        IDirect3DQuery9* queries[WaterQueriesPerFrame]{};
        int issued = 0;
        uint32_t frame = ~0u;
        bool pending = false;
    };
    WaterQueries waterQueries[WaterQueryFrames];
    int waterSlot = 0;
    bool bWaterQueryOpen = false;
    bool bWaterQueriesFailed = false;
    uint32_t firstWaterCaptureQuery = ~0u;
    uint32_t waterAnswerFrame = ~0u;    // the scene frame of the latest query answered
    uint64_t waterAnswerPixels = 0;
    uint32_t waterDecided = ~0u;
    bool bWaterUnseen = false;
    // Stats: frames of the water's reflection left out with no water seen, drawn with it seen or not known; water draws
    // measured, answers that never came
    uint32_t nWaterUnseenFrames = 0, nWaterSeenFrames = 0, nWaterUnknownFrames = 0, nWaterQueries = 0, nWaterLost = 0;
    uint64_t waterPixelsSum = 0;

    void ReleaseWaterQueries()
    {
        for (auto& w : waterQueries)
        {
            for (auto& q : w.queries)
                if (q)
                {
                    q->Release();
                    q = nullptr;
                }
            w = {};
        }
        bWaterQueryOpen = false;
        firstWaterCaptureQuery = waterAnswerFrame = ~0u;
    }

    // A device reset gives the queries back on the render thread, which uses them: the game resets on the main thread
    // while this thread still draws
    std::atomic<bool> bWaterQueriesStale = false;
    void DropStaleWaterQueries()
    {
        if (bWaterQueriesStale.exchange(false))
            ReleaseWaterQueries();
    }

    // The answers back, without waiting: each frame's sum once all its queries have answered
    void PollWaterQueries()
    {
        for (auto& w : waterQueries)
        {
            if (!w.pending)
                continue;
            uint64_t sum = 0;
            bool ready = true, failed = false;
            for (int i = 0; i < w.issued && ready; ++i)
            {
                DWORD pixels = 0;
                const auto hr = w.queries[i]->GetData(&pixels, sizeof(pixels), 0);
                if (hr == S_OK)
                    sum += pixels;
                else if (hr == S_FALSE)
                    ready = false;
                else
                    failed = true, ready = false;
            }
            if (failed || (!ready && TemporalAA::SceneFrame - w.frame > WaterAnswerMaxAge))
            {
                w.pending = false;
                nWaterLost++;
                continue;
            }
            if (!ready)
                continue;
            w.pending = false;
            if (waterAnswerFrame == ~0u || int32_t(w.frame - waterAnswerFrame) > 0)
            {
                waterAnswerFrame = w.frame;
                waterAnswerPixels = sum;
            }
        }
    }

    // Once a scene frame: no water seen by an answer at most WaterAnswerMaxAge frames old
    bool WaterUnseen()
    {
        const uint32_t frame = TemporalAA::SceneFrame;
        if (waterDecided == frame)
            return bWaterUnseen;
        waterDecided = frame;
        DropStaleWaterQueries();
        PollWaterQueries();
        const bool known = waterAnswerFrame != ~0u && frame - waterAnswerFrame <= WaterAnswerMaxAge;
        bWaterUnseen = known && waterAnswerPixels == 0;
        (bWaterUnseen ? nWaterUnseenFrames : known ? nWaterSeenFrames : nWaterUnknownFrames)++;
        if (known)
            waterPixelsSum += waterAnswerPixels;
        return bWaterUnseen;
    }

    // Once a scene frame for each kind: left out when it was drawn the frame before and the camera hardly moved since
    bool SkipThisFrame(Kind kind)
    {
        auto& h = halfRates[kind];
        uint32_t frame = TemporalAA::SceneFrame;
        if (!frame)
            return false;
        if (h.decided != frame)
        {
            h.decided = frame;
            h.skip = h.drawn + 1 == frame && !CameraMovedSince(h.position, h.forward, MoveSquared, TurnCos);
            if (h.skip)
                h.skipped++;
            else
            {
                h.kept++;
                h.drawn = frame;
                KeepCamera(h.position, h.forward);
            }
        }
        return h.skip;
    }

    // The sky's sun (gta_atmoscatt_clouds' SunDirection, y up): unlike gDirectionalLight it stays the sun at night
    size_t nSunDirectionIdx = SIZE_MAX;
    bool bSunLow = false;
    bool bCascadeAtNight = false; // IsNight() at the last cascade drawn

    bool IsNight()
    {
        float elevation = SunElevation();
        if (fSunLowBelow > -90.0f && !std::isnan(elevation))
        {
            // Half a degree of hysteresis, so the cascades don't come and go on the threshold
            bSunLow = elevation < fSunLowBelow + (bSunLow ? 0.5f : 0.0f);
            return bSunLow;
        }
        if (!CClock::ms_nGameClockHours)
            return false;
        auto hours = CClock::GetHours();
        return hours >= NightFrom || hours < NightTo;
    }

    // By name each time: a target the game makes again, as on a device reset, can take the address of another
    Kind KindOf(rage::grcRenderTargetPC* rt)
    {
        if (!rt)
            return None;
        Kind kind = None;
        if (auto name = rt->mName)
        {
            if (!strcmp(name, "CASCADE_TARGET_R32"))
                kind = CascadeTarget;
            else if (!strcmp(name, "CASCADE_ATLAS"))
                kind = CascadeAtlas;
            else if (!strcmp(name, "WATER_REFLECTION_COLOUR"))
                kind = WaterReflection;
            else if (!strcmp(name, "REFLECTION_MAP_COLOUR"))
                kind = ReflectionMap;
            else if (!strncmp(name, "SHADOW_MAP_COLOUR", 17))
                kind = LampShadow;
            else if (!strncmp(name, "_DEFERRED_GBUFFER_", 18))
                kind = DeferredGbuffer;
        }
        return kind;
    }

    // What is dropped now: draws alone (the night's cascades), or everything that writes (a pass left out this frame)
    enum class Drop : uint8_t { Nothing, Draws, Everything };
    Drop drop = Drop::Nothing;

    // The locks of target index 0, innermost last, and what each drops
    struct Lock
    {
        Kind kind;
        Drop drop;
        rage::grcRenderTargetPC* target;
        int8_t intoAtlas = -1;
        uint8_t divisor = 1;
        bool statesTraced = false;
        bool environment = false;
        uint32_t firstDraw = 0;
    };
    Lock stack[16]{};
    int depth = 0;
    bool bLockHooked = false;
    uint32_t nLocks = 0;
    uint32_t nViewports = 0;
    uint32_t nDraws = 0;
    float environmentInverse[4][4]{};
    uint32_t environmentLock = 0;
    uint32_t dropped[Kinds]{};

    // The far cascades by day: the cascades' passes counted, and where the camera was at each one's last draw
    constexpr float CascadeMoveSquared = 0.3f * 0.3f;
    constexpr float CascadeTurnCos = 0.99996f;  // half a degree
    struct FarCascade
    {
        uint32_t drawn = ~0u;
        float position[3]{}, forward[3]{};
        uint32_t skipped = 0, kept = 0;
    };
    FarCascade farCascades[3];  // the second, third and fourth
    uint32_t cascadeFrame = ~0u, cascadeCount = 0;
    uint32_t passSeq = 0;       // the cascades' passes, one a scene frame by day
    bool skippedInPass[4]{};
    bool bAtlasLeftOut = false;
    int lastCascade = -1;       // the index of the cascade CascadeDrop decided last, -1 at night
    uint32_t cascadeSide = 2048;                // CASCADE_TARGET_R32's, texels

    // CascadesIntoAtlas: each cascade is drawn straight into its quarter of CASCADE_ATLAS instead of into
    // CASCADE_TARGET_R32 and then copied there by one draw of cascadeConvert's convert pass 1 (CE 0x92cb30, some 1.5 ms
    // on an integrated GPU for the four 2048x2048 quarters). That pass stores 0.5 - 0.0005 x of the depth x the casters
    // write (their vertex shaders put gShadowMatrix's w column in a texcoord, the pixel shaders write it out), and the
    // shaders that read the atlas convert their own depth the same way (c139). So for the cascades' draws the matrix's
    // w column becomes 0.5 - 0.0005 w (in CE 0x92dd20 called from the cascade's own callback, CE 0x92dd70), the target
    // becomes the atlas with a depth buffer of its size, the viewport moves to the quarter, the game's fill of the target
    // with -3.4e38 (no caster, convert pass 0 in CE 0x92c740) becomes a clear to 1.0 (above any converted depth within
    // 1000 m), and the copy is left out.
    uintptr_t cascadeMatrixReturn = 0;      // where CE 0x92dd20 returns to in the cascade's callback
    bool pendingIntoAtlas[4]{};             // the cascade's matrix was made for the atlas
    rage::grcRenderTargetPC* atlasTarget = nullptr;
    IDirect3DSurface9* atlasDepth = nullptr;
    bool bFillPending = false;
    uint32_t intoAtlas = 0, intoAtlasFailed = 0;

    // FarCascadesResolution: drawn into the atlas, the fourth cascade (85 to 256 m) takes 1/n of the side (1024 of 2048
    // at 2), in the corner of its quarter at its left and top edge: a quarter of the texels to fill. The third, from 30 m
    // on, showed so on nearby walls. Its casters get a viewport of that corner (the game's window of the cascade goes
    // into it whole), and the shaders that read it the same window onto it (ShrinkCascades); the texel of the shaders'
    // filter stays the atlas's, so its shadows are softer by n as well as coarser.
    uint32_t nFarDivisor = 2;
    uint32_t wholeClears[4]{};      // the divisor each quarter was last cleared whole for
    uint32_t shrunk = 0, shrinkMisses = 0;
    bool bShrinkHooked = false;     // the fit's hook that reads them so is in place
    const uint32_t* pFitIndex = nullptr;    // the copy the fit writes (CE 0x1174790), of those at frameCopies, 0x270 each
    uintptr_t frameCopies = 0;

    uint32_t DivisorFor(int index)
    {
        return bShrinkHooked && index == 3 && (nFarDivisor == 2 || nFarDivisor == 4) ? nFarDivisor : 1;
    }

    bool IntoAtlasReady()
    {
        return bCascadesIntoAtlas && atlasTarget && atlasTarget->mD3DTexture && (bCascadesAtNight || !IsNight()) &&
            !(pSkipIndependentPasses && pSkipIndependentPasses());
    }

    // The quarter of the atlas a cascade drawn into it takes: clears and scissor go by it explicitly, as a clear by the
    // viewport alone or a scissor rectangle the game set for its own target would land in the first quarter
    D3DRECT Quarter(int index)
    {
        return { LONG(index) * LONG(cascadeSide), 0, LONG(index + 1) * LONG(cascadeSide), LONG(cascadeSide) };
    }

    // 0.5 - 0.0005 of the depth the casters write
    void MatrixForAtlas(float* matrix)
    {
        matrix[3] *= -0.0005f;
        matrix[7] *= -0.0005f;
        matrix[11] *= -0.0005f;
        matrix[15] = 0.5f - 0.0005f * matrix[15];
    }

    HRESULT(__stdcall* RealSetViewport)(IDirect3DDevice9*, const D3DVIEWPORT9*) = nullptr;
    HRESULT(__stdcall* RealSetScissorRect)(IDirect3DDevice9*, const RECT*) = nullptr;

    // The game's lock just bound CASCADE_TARGET_R32: the atlas and a depth buffer of its size instead
    bool BindAtlas(IDirect3DDevice9* device, int index, uint32_t divisor)
    {
        IDirect3DSurface9* surface = nullptr;
        if (!device || !atlasTarget || !atlasTarget->mD3DTexture || FAILED(atlasTarget->mD3DTexture->GetSurfaceLevel(0, &surface)))
            return false;
        D3DSURFACE_DESC desc{}, depthDesc{};
        surface->GetDesc(&desc);
        if (atlasDepth)
        {
            atlasDepth->GetDesc(&depthDesc);
            if (depthDesc.Width != desc.Width || depthDesc.Height != desc.Height)
            {
                atlasDepth->Release();
                atlasDepth = nullptr;
            }
        }
        if (!atlasDepth)
            device->CreateDepthStencilSurface(desc.Width, desc.Height, D3DFMT_D24S8, D3DMULTISAMPLE_NONE, 0, FALSE, &atlasDepth, nullptr);
        bool fits = atlasDepth && desc.Width == cascadeSide * 4 && desc.Height == cascadeSide;
        // Not while the atlas is still on a sampler (the lighting's s15 from the frame before): drawn into while bound
        // for reading, DXVK took every draw as a feedback loop and the frame lost a third of its rate. Through the game's
        // device wrapper and the device both, so the wrapper binds it again for the lighting.
        if (fits)
            if (auto wrapper = rage::grcDevice::GetD3DDevice())
            {
                static constexpr DWORD stages[] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
                    D3DVERTEXTEXTURESAMPLER0, D3DVERTEXTEXTURESAMPLER1, D3DVERTEXTEXTURESAMPLER2, D3DVERTEXTEXTURESAMPLER3 };
                for (DWORD stage : stages)
                {
                    IDirect3DBaseTexture9* bound = nullptr;
                    device->GetTexture(stage, &bound);
                    bool atlas = bound == atlasTarget->mD3DTexture ||
                        (RageDirect3DDevice9::g_TexturesBySampler && RageDirect3DDevice9::GetTexture(stage) == atlasTarget->mD3DTexture);
                    if (bound)
                        bound->Release();
                    if (atlas)
                        RageDirect3DDevice9::SetTextureBoth(wrapper, stage, nullptr);
                }
            }
        // The viewport the game's lock set for its own target (its depth range is kept)
        D3DVIEWPORT9 viewport{};
        device->GetViewport(&viewport);
        bool bound = fits && SUCCEEDED(device->SetRenderTarget(0, surface)) && SUCCEEDED(device->SetDepthStencilSurface(atlasDepth));
        surface->Release();
        // SetRenderTarget left the viewport and the scissor on the whole atlas, and the game's device wrapper does not
        // send again the viewport it takes as set already: the cascade was drawn over all four quarters
        if (bound && RealSetViewport && RealSetScissorRect)
        {
            DWORD side = cascadeSide / divisor;
            D3DVIEWPORT9 quarter{ DWORD(index) * cascadeSide, 0, side, side, viewport.MinZ, viewport.MaxZ };
            RealSetViewport(device, &quarter);
            RECT rect{ LONG(index) * LONG(cascadeSide), 0, LONG(index) * LONG(cascadeSide) + LONG(side), LONG(side) };
            RealSetScissorRect(device, &rect);
        }
        return bound;
    }
    bool bNightCascade = false;     // the cascade just locked was the night's, its draws left out
    uint32_t nightAtlasFrame = ~0u;  // the scene frame the night's atlas was last cleared in

    // A cascade left out is read with the matrix it was drawn with. The shaders take the cascades as one matrix
    // (gShadowMatrix: light x, y and depth of a world position) and, for each cascade, a scale and an offset of x and y
    // (gShadowParam0123, 4567, 891113 and 14151617, c57, c58, c59 and c56 in deferred_lighting: x and y scales, x and y
    // offsets, each four running sums over the cascades, the nearest first). The render thread sets them from the frame's
    // copy of the cascades (CE 0x11a1c50 + 0x270 a copy) in CE 0x92d7f0, after the cascades' pass: the matrix from it in
    // CE 0x92dd20, then the rest. The game fits the matrix to the view anew every frame: x and y turn with the camera's
    // heading, the depth moves with the camera, and even a still camera has it rescaled and moved by a few texels of the
    // fourth cascade from one frame to the next (a trace of 300 frames, CascadeMatrixTrace). A kept cascade is read
    // with this frame's matrix scaled and moved to match the one it was drawn with at the camera; what can't be matched
    // so (a turn, which needs a rotation the shaders don't have, and the depth, whose per-cascade biases are constants
    // of the shaders) has to stay under FoldTexels at the cascade's far edge and FoldDepth, or it is drawn.
    constexpr float FoldTexels = 0.5f;
    constexpr float FoldDepth = 0.05f;          // metres
    const float (&CascadeReach)[4] = fCascadeDistances;     // metres from the camera, as shadows.ixx sets them
    bool bFollow = false;                       // both hooks in place
    bool bMatrixTrace = false;
    struct CascadeLook
    {
        uint32_t seq = ~0u;
        float matrix[16]{};
        float values[4]{};  // x and y scales, x and y offsets
    };
    CascadeLook looks[4];
    float caughtMatrix[16]{};
    bool matrixCaught = false;
    float lastMatrix[16]{}, previousMatrix[16]{};
    float lastValues[4][4]{}, previousValues[4][4]{};   // the game's, a cascade each
    uint32_t matricesSeen = 0, processedSeq = ~0u;
    uintptr_t setterReturn = 0;     // where CE 0x92dd20 returns to in the setter
    uint32_t folded = 0, misses = 0;
    float largestTexels = 0.0f, largestDepth = 0.0f;

    float Dot(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

    // Cascade k drawn with matrix am and scales and offsets av, read through matrix bm: the scales and offsets that
    // match it at the camera, and how far it is off at the cascade's reach in texels and in depth in metres
    struct Fold { float values[4]; float texels; float depth; };
    Fold FoldCascade(int k, const float* am, const float* av, const float* bm)
    {
        Fold f{ { av[0], av[1], av[2], av[3] }, 1e9f, 1e9f };
        if (!pCamera)
            return f;
        const float* camera = pCamera;
        f.texels = 0.0f;
        for (int axis = 0; axis < 2; axis++)
        {
            float A[3] = { am[axis], am[4 + axis], am[8 + axis] }, B[3] = { bm[axis], bm[4 + axis], bm[8 + axis] };
            float bb = Dot(B, B);
            if (!(bb > 0.0f))
            {
                f.texels = 1e9f;
                return f;
            }
            float scale = av[axis] * Dot(A, B) / bb;
            float atA = Dot(A, camera) + am[12 + axis], atB = Dot(B, camera) + bm[12 + axis];
            f.values[axis] = scale;
            f.values[2 + axis] = av[2 + axis] + atA * av[axis] - atB * scale;
            float r[3] = { A[0] * av[axis] - B[0] * scale, A[1] * av[axis] - B[1] * scale, A[2] * av[axis] - B[2] * scale };
            // uv a metre the two still differ by; x spans the atlas's four cascades, y one
            float texelsPerUV = float(cascadeSide) * (axis == 0 ? 4.0f : 1.0f);
            f.texels = std::max(f.texels, std::sqrt(Dot(r, r)) * CascadeReach[k] * texelsPerUV);
        }
        float A[3] = { am[3], am[7], am[11] }, B[3] = { bm[3], bm[7], bm[11] };
        float perMetre = std::sqrt(Dot(B, B));
        if (!(perMetre > 0.0f))
            return f;
        float d[3] = { A[0] - B[0], A[1] - B[1], A[2] - B[2] };
        f.depth = (std::abs(Dot(A, camera) + am[15] - Dot(B, camera) - bm[15]) + std::sqrt(Dot(d, d)) * CascadeReach[k]) / perMetre;
        return f;
    }

    bool FoldFits(const Fold& f)
    {
        return f.texels <= FoldTexels && f.depth <= FoldDepth;
    }

    // From the last two passes: cascade k kept from the one before would have fitted the last, so it likely will this one
    bool Followable(int k)
    {
        return bFollow && matricesSeen >= 2 && FoldFits(FoldCascade(k, previousMatrix, previousValues[k], lastMatrix));
    }

    Drop CascadeDrop()
    {
        bAtlasLeftOut = false;
        lastCascade = -1;
        if (pSkipIndependentPasses && pSkipIndependentPasses())
        {
            // This staging target is never sampled by the independent
            // camera. Keep the neutral atlas clear for native consumers,
            // but skip per-cascade clears and copies as well as casters.
            bNightCascade = true;
            return Drop::Everything;
        }
        bCascadeAtNight = IsNight();
        bNightCascade = !bCascadesAtNight && bCascadeAtNight;
        if (bNightCascade)
            return Drop::Draws;     // its quarter of the atlas is cleared by LockTarget instead
        uint32_t frame = TemporalAA::SceneFrame;
        if (frame != cascadeFrame)
        {
            cascadeFrame = frame;
            cascadeCount = 0;
            passSeq++;
            for (auto& s : skippedInPass)
                s = false;
        }
        uint32_t index = cascadeCount++;
        lastCascade = index < 4 ? int(index) : -1;
        // MidCascadeHalfRate: the second joins them, left out in the frames the fourth is drawn in
        bool farOne = bFarCascadesHalfRate && (index == 2 || index == 3);
        bool midOne = bMidCascadeHalfRate && index == 1;
        if (!frame || (!farOne && !midOne))
            return Drop::Nothing;
        // The third left out in even frames, the fourth in odd ones (the second in even ones), each only right after a
        // pass it was drawn in, and while the camera keeps still or the kept one can follow it
        auto& c = farCascades[index - 1];
        bool turn = ((frame + index + (index == 1 ? 1 : 0)) & 1) == 0;
        // Without the setter's hooks, only while the camera keeps still
        bool fits = bFollow ? Followable(index) : !CameraMovedSince(c.position, c.forward, CascadeMoveSquared, CascadeTurnCos);
        bool skip = turn && c.drawn + 1 == passSeq && fits;
        skippedInPass[index] = skip;
        if (skip)
            c.skipped++;
        else
        {
            c.kept++;
            c.drawn = passSeq;
            KeepCamera(c.position, c.forward);
        }
        bAtlasLeftOut = skip;
        return skip ? Drop::Everything : Drop::Nothing;
    }

    // The matrix trace: some passes of the matrix, the cascades' scales and offsets and what was left out
    std::vector<std::string> matrixTrace;
    uint32_t matrixTraceFrom = 0;
    constexpr uint32_t MatrixTracePasses = 300;

    void TraceMatrix(const float (&values)[4][4], const float* matrix, float texels, float depth)
    {
        if (!matrixTraceFrom || passSeq < matrixTraceFrom)
            return;
        if (passSeq >= matrixTraceFrom + MatrixTracePasses)
        {
            std::string text = "pass, camera position and forward, gShadowMatrix rows, how far the kept cascades are off at their reach, then for each cascade x/y scale and offset (* left out)\n";
            for (auto& line : matrixTrace)
                text += line + "\n";
            FusionLog::WriteText("RenderSkip", "Matrix", text);
            matrixTrace.clear();
            matrixTraceFrom = 0;
            return;
        }
        std::string line = std::format("{}", passSeq);
        if (pCamera)
            line += std::format(" cam {:.2f} {:.2f} {:.2f} fwd {:.3f} {:.3f} {:.3f}", pCamera[0], pCamera[1], pCamera[2], pCamera[-8], pCamera[-7], pCamera[-6]);
        line += " M";
        for (int i = 0; i < 16; i++)
            line += std::format("{}{:.6g}", i % 4 ? " " : " | ", matrix[i]);
        line += std::format(" | kept ones off {:.2f} texels, {:.3f} m deep;", texels, depth);
        for (int k = 0; k < 4; k++)
            line += std::format(" c{}{} {:.6g} {:.6g} {:.6g} {:.6g};", k + 1, skippedInPass[k] ? "*" : "", values[k][0], values[k][1], values[k][2], values[k][3]);
        matrixTrace.push_back(std::move(line));
    }

    // The setter, before the scales and offsets go out: once a pass, the ones drawn are kept and the ones left out get
    // the scales and the moved offsets of the pass they were drawn in
    void FollowCascades(float* frameCopy)
    {
        if (!matrixCaught)
            return;
        matrixCaught = false;
        if (processedSeq == passSeq)
            return;     // done in this pass's copy already, which keeps it
        processedSeq = passSeq;
        memcpy(previousMatrix, lastMatrix, sizeof(lastMatrix));
        memcpy(lastMatrix, caughtMatrix, sizeof(lastMatrix));
        matricesSeen++;

        // Four vectors of running sums: value of cascade k = the sum of the first k + 1 terms
        float values[4][4];
        for (int v = 0; v < 4; v++)
        {
            float sum = 0.0f;
            for (int k = 0; k < 4; k++)
            {
                sum += frameCopy[v * 4 + k];
                values[k][v] = sum;
            }
        }
        memcpy(previousValues, lastValues, sizeof(lastValues));
        memcpy(lastValues, values, sizeof(lastValues));
        float passTexels = 0.0f, passDepth = 0.0f;
        for (int k = 0; k < 4; k++)
        {
            auto& look = looks[k];
            if (!skippedInPass[k])
            {
                look.seq = passSeq;
                memcpy(look.matrix, lastMatrix, sizeof(look.matrix));
                memcpy(look.values, values[k], sizeof(look.values));
                continue;
            }
            if (look.seq + 1 != passSeq)
            {
                misses++;
                continue;
            }
            // Matched as well as it goes even when it is off more than it should: the game's own values are further off
            auto fold = FoldCascade(k, look.matrix, look.values, lastMatrix);
            memcpy(values[k], fold.values, sizeof(fold.values));
            passTexels = std::max(passTexels, fold.texels);
            passDepth = std::max(passDepth, fold.depth);
            if (FoldFits(fold))
                folded++;
            else
                misses++;
        }
        largestTexels = std::max(largestTexels, passTexels);
        largestDepth = std::max(largestDepth, passDepth);
        for (int v = 0; v < 4; v++)
            for (int k = 0; k < 4; k++)
                frameCopy[v * 4 + k] = values[k][v] - (k ? values[k - 1][v] : 0.0f);
        TraceMatrix(values, lastMatrix, passTexels, passDepth);
    }

    // FarCascadesResolution, right after the fit (CE 0x928bb2, the main thread): the frame copy's scales and offsets of
    // the far cascade go to the corner of its quarter. It has to be here: the setter (CE 0x92d7f0) runs on the main
    // thread too, for the copy just fitted, where what it sets goes into the draw list the lighting is drawn from, and
    // only later on the render thread for the lamps; shrunk in the render thread's setter, after the cascades were
    // drawn, the sun's light read the whole quarter and the shadows lay elsewhere, moving with the camera. A scale and
    // offset put the cascade's window (the bounds +0x1f0 min x, +0x200 min y, +0x210 max x, +0x220 max y, a float a
    // cascade) onto the quarter, u = t * scale + offset, one bound at its left or top edge (u k / 4, v 0); 1/n of the
    // side keeps that edge: u' = edge + (u - edge) / n. FollowCascades folds them like the game's.
    void ShrinkCascades()
    {
        if (!bCascadesIntoAtlas || !atlasTarget || !pFitIndex || !frameCopies || DivisorFor(3) <= 1)
            return;
        float* frame = (float*)(frameCopies + *pFitIndex * 0x270);
        float values[4][4];
        for (int v = 0; v < 4; v++)
        {
            float sum = 0.0f;
            for (int k = 0; k < 4; k++)
            {
                sum += frame[v * 4 + k];
                values[k][v] = sum;
            }
        }
        for (int k = 3; k < 4; k++)
        {
            float n = float(DivisorFor(k));
            for (int axis = 0; axis < 2; axis++)
            {
                float scale = values[k][axis], offset = values[k][2 + axis];
                float a = frame[(axis ? 0x200 : 0x1f0) / 4 + k] * scale + offset;
                float b = frame[(axis ? 0x220 : 0x210) / 4 + k] * scale + offset;
                float edge = axis ? 0.0f : float(k) * 0.25f;
                // No bound at the edge: read as the game has it, this once wrong, and the next ones drawn whole
                if (std::min(std::abs(a - edge), std::abs(b - edge)) >= 0.01f)
                {
                    shrinkMisses++;
                    nFarDivisor = 1;
                    return;
                }
            }
            for (int axis = 0; axis < 2; axis++)
            {
                float edge = axis ? 0.0f : float(k) * 0.25f;
                values[k][axis] /= n;
                values[k][2 + axis] = edge + (values[k][2 + axis] - edge) / n;
            }
            shrunk++;
        }
        for (int v = 0; v < 4; v++)
            for (int k = 0; k < 4; k++)
                frame[v * 4 + k] = values[k][v] - (k ? values[k - 1][v] : 0.0f);
    }

    Drop DropFor(Kind kind)
    {
        switch (kind)
        {
        case CascadeTarget: return CascadeDrop();
        case CascadeAtlas:
        {
            // The draw that puts the cascade just drawn into its quarter (drawn there already with CascadesIntoAtlas); the
            // night's quarter is cleared by LockTarget
            bool leftOut = bAtlasLeftOut || bNightCascade;
            bAtlasLeftOut = false;
            return leftOut ? Drop::Everything : Drop::Nothing;
        }
        case WaterReflection:
            if ((pSkipIndependentPasses && pSkipIndependentPasses()) || (bWaterReflectionWhenSeen && WaterUnseen()))
                return Drop::Everything;
            [[fallthrough]];
        case ReflectionMap:
            // The camera still needs the upper hemisphere outside its field of view.
            if (pSkipIndependentPasses && pSkipIndependentPasses() &&
                !(pKeepCameraEnvironment && pKeepCameraEnvironment()))
                return Drop::Everything;
            return bReflectionsHalfRate && SkipThisFrame(kind) ? Drop::Everything : Drop::Nothing;
        case LampShadow:
            return (pSkipIndependentPasses && pSkipIndependentPasses()) ? Drop::Draws : Drop::Nothing;
        case DeferredGbuffer:
            return (bSkipRage3D && pSkipIndependentPasses && pSkipIndependentPasses()) ? Drop::Draws : Drop::Nothing;
        default: return Drop::Nothing;
        }
    }

    void Refresh()
    {
        drop = depth > 0 ? stack[depth - 1].drop : Drop::Nothing;
    }

    // The trace: one line an event, for two scene frames
    std::vector<std::string> trace;
    uint32_t traceFrom = 0, traceUntil = 0;
    bool traceDone = false;
    uint32_t traceDraws = 0;

    bool Tracing()
    {
        if (!bTrace || traceDone || !traceFrom)
            return false;
        uint32_t frame = TemporalAA::SceneFrame;
        if (frame >= traceUntil)
        {
            if (traceDraws)
                trace.push_back(std::format("  {} draws", traceDraws));
            traceDraws = 0;
            std::string text = std::format("two frames from scene frame {}, at {:02}:00 on the game's clock:\n", traceFrom,
                CClock::ms_nGameClockHours ? CClock::GetHours() : 0);
            for (auto& line : trace)
                text += line + "\n";
            FusionLog::WriteText("RenderSkip", "Trace", text);
            trace.clear();
            traceDone = true;
            return false;
        }
        return frame >= traceFrom;
    }

    void TraceEvent(std::string&& line)
    {
        if (!Tracing())
            return;
        if (traceDraws)
            trace.push_back(std::format("  {} draws", traceDraws));
        traceDraws = 0;
        if (trace.size() < 4000)
            trace.push_back(std::move(line));
    }

    std::string TargetName(rage::grcRenderTargetPC* rt)
    {
        return rt ? (rt->mName ? rt->mName : "unnamed") : "none";
    }

    HRESULT(__stdcall* RealDrawPrimitive)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT) = nullptr;
    HRESULT(__stdcall* RealDrawIndexedPrimitive)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT) = nullptr;
    HRESULT(__stdcall* RealDrawPrimitiveUP)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, const void*, UINT) = nullptr;
    HRESULT(__stdcall* RealDrawIndexedPrimitiveUP)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT, UINT, const void*, D3DFORMAT, const void*, UINT) = nullptr;
    HRESULT(__stdcall* RealClear)(IDirect3DDevice9*, DWORD, const D3DRECT*, DWORD, D3DCOLOR, float, DWORD) = nullptr;
    HRESULT(__stdcall* RealStretchRect)(IDirect3DDevice9*, IDirect3DSurface9*, const RECT*, IDirect3DSurface9*, const RECT*, D3DTEXTUREFILTERTYPE) = nullptr;
    HRESULT(__stdcall* RealColorFill)(IDirect3DDevice9*, IDirect3DSurface9*, const RECT*, D3DCOLOR) = nullptr;

    // The colour of a cascade drawn into the atlas. A clear goes no further than the viewport, so a far cascade's corner
    // is all that is cleared each pass; the quarter around it, which the shaders' filter touches at the window's edge,
    // is cleared whole once, or it would keep what was drawn there before
    void ClearQuarter(IDirect3DDevice9* device, int index, uint32_t divisor, D3DCOLOR colour, float z, DWORD stencil)
    {
        auto quarter = Quarter(index);
        if (wholeClears[index] == divisor)
        {
            RealClear(device, 1, &quarter, D3DCLEAR_TARGET, colour, z, stencil);
            return;
        }
        wholeClears[index] = divisor;
        D3DVIEWPORT9 saved{}, whole{ DWORD(index) * cascadeSide, 0, cascadeSide, cascadeSide, 0.0f, 1.0f };
        DWORD scissor = FALSE;
        device->GetViewport(&saved);
        device->GetRenderState(D3DRS_SCISSORTESTENABLE, &scissor);
        RealSetViewport(device, &whole);
        device->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
        RealClear(device, 1, &quarter, D3DCLEAR_TARGET, colour, z, stencil);
        device->SetRenderState(D3DRS_SCISSORTESTENABLE, scissor);
        RealSetViewport(device, &saved);
    }

    using LockFn = void(__thiscall*)(void*, uint32_t, rage::grcRenderTargetPC*, rage::grcRenderTargetPC*, uint32_t, bool, uint32_t);
    using UnlockFn = void(__thiscall*)(void*, uint32_t, void*, int32_t);
    LockFn pfnLock = nullptr;
    UnlockFn pfnUnlock = nullptr;

    // The pass is decided before the game's lock, which may clear the target already
    void __fastcall LockTarget(void* factory, void*, uint32_t index, rage::grcRenderTargetPC* color, rage::grcRenderTargetPC* depthTarget, uint32_t a5, bool a6, uint32_t mip)
    {
        if (index == 0)
        {
            // A lock the game never undid would grow it for good; deeper than any nesting it uses, it starts over
            if (depth >= int(std::size(stack)))
                depth = 0;
            auto target = color ? color : depthTarget;
            auto kind = KindOf(target);
            if (kind == CascadeTarget && target->mWidth)
                cascadeSide = target->mWidth;
            if (kind == CascadeAtlas)
                atlasTarget = target;
            stack[depth++] = { kind, DropFor(kind), target };
            stack[depth - 1].environment = kind == ReflectionMap && color;
            stack[depth - 1].firstDraw = nDraws;
            ++nLocks;
            Refresh();
            if (Tracing())
                TraceEvent(std::format("lock {} (colour {}, depth {}){}", TargetName(target), TargetName(color), TargetName(depthTarget),
                    drop == Drop::Nothing ? "" : drop == Drop::Draws ? ", draws left out" : ", left out"));
        }
        pfnLock(factory, index, color, depthTarget, a5, a6, mip);
        // A cascade whose matrix was made for the atlas is drawn there; one left out this frame needs no target
        if (index == 0 && depth > 0 && stack[depth - 1].kind == CascadeTarget && lastCascade >= 0 && pendingIntoAtlas[lastCascade])
        {
            auto& lock = stack[depth - 1];
            if (lock.drop == Drop::Everything)
                bAtlasLeftOut = true;
            else if (lock.drop != Drop::Nothing)
                ;   // the night's: its quarter of the atlas is cleared below
            else if (uint32_t divisor = DivisorFor(lastCascade); BindAtlas(RageDirect3DDevice9::GetRuntimeDevice(), lastCascade, divisor))
            {
                lock.intoAtlas = int8_t(lastCascade);
                lock.divisor = uint8_t(divisor);
                bAtlasLeftOut = true;
                intoAtlas++;
                if (Tracing())
                {
                    auto device = RageDirect3DDevice9::GetRuntimeDevice();
                    DWORD scissor = 0;
                    RECT rect{};
                    device->GetRenderState(D3DRS_SCISSORTESTENABLE, &scissor);
                    device->GetScissorRect(&rect);
                    TraceEvent(std::format("cascade {} drawn into the atlas, quarter {}; scissor {} {} {} {} {}", lastCascade + 1, lastCascade,
                        scissor ? "on" : "off", rect.left, rect.top, rect.right, rect.bottom));
                }
            }
            else
            {
                // Its casters wrote converted depths into the target, which the copy would convert again: this frame's
                // cascade is wrong, the next ones go the game's way
                intoAtlasFailed++;
                bCascadesIntoAtlas = false;
            }
        }
        // The night's quarter of the atlas, bound now: 1.0 in it, which the lighting takes as lit for any depth. The atlas
        // holds 0.5 - 0.0005 z of the casters (cascadeConvert) and a point is lit where that is no less than its own; the
        // cascade cleared to 1.0 and copied there as before was a caster at z 1, which shadowed everything on one side of
        // that plane through the light's space: one long straight shadow over walls and roofs, moving with the camera
        if (index == 0 && depth > 0 && stack[depth - 1].kind == CascadeAtlas && stack[depth - 1].drop == Drop::Everything &&
            bNightCascade && RealClear)
        {
            bNightCascade = false;
            // All of it, once a frame: a clear takes only the viewport, which may still be the cascade's
            auto device = RageDirect3DDevice9::GetRuntimeDevice();
            IDirect3DSurface9* surface = nullptr;
            D3DSURFACE_DESC desc{};
            if (device && nightAtlasFrame != TemporalAA::SceneFrame && SUCCEEDED(device->GetRenderTarget(0, &surface)) && surface)
            {
                surface->GetDesc(&desc);
                surface->Release();
                nightAtlasFrame = TemporalAA::SceneFrame;
                D3DVIEWPORT9 saved{}, whole{ 0, 0, desc.Width, desc.Height, 0.0f, 1.0f };
                DWORD scissor = FALSE;
                device->GetViewport(&saved);
                device->GetRenderState(D3DRS_SCISSORTESTENABLE, &scissor);
                device->SetViewport(&whole);
                device->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
                RealClear(device, 0, nullptr, D3DCLEAR_TARGET, 0xFFFFFFFF, 1.0f, 0);
                device->SetRenderState(D3DRS_SCISSORTESTENABLE, scissor);
                device->SetViewport(&saved);
            }
        }
    }

    // Unlocked while still counted: a resolve the game makes then goes with its pass
    void __fastcall UnlockTarget(void* factory, void*, uint32_t index, void* resolveFlags, int32_t unused)
    {
        if (pBeforeWaterUnlock && index == 0 && depth > 0 && stack[depth - 1].kind == WaterReflection)
            pBeforeWaterUnlock(stack[depth - 1].drop != Drop::Nothing);
        if (pBeforeEnvironmentUnlock && index == 0 && depth > 0)
        {
            const auto& pass = stack[depth - 1];
            if (pass.environment && pass.drop == Drop::Nothing && nDraws - pass.firstDraw > 2)
                pBeforeEnvironmentUnlock(pass.target->mD3DTexture, environmentLock == nLocks ? environmentInverse : nullptr);
        }
        IDirect3DTexture9* written = nullptr;
        if (pTextureWritten && index == 0 && depth > 0)
        {
            const auto& pass = stack[depth-1];
            if (pass.target && pass.drop == Drop::Nothing && nDraws != pass.firstDraw)
                written = pass.target->mD3DTexture;
        }
        pfnUnlock(factory, index, resolveFlags, unused);
        if (written) pTextureWritten(written); // opaque identity only
        if (index != 0 || depth == 0)
            return;
        if (Tracing())
            TraceEvent(std::format("unlock {}", TargetName(stack[depth - 1].target)));
        depth--;
        Refresh();
    }


    bool DropDraw(IDirect3DDevice9* drawDevice)
    {
        if (auto first = pFirstBatchDraw)
        {
            pFirstBatchDraw = nullptr;
            first(drawDevice);
        }
        ++nDraws;
        if (Tracing())
            traceDraws++;
        // The game's fill of a cascade drawn into the atlas: a clear of its quarter to 1.0 instead
        bool fill = bFillPending;
        if (!fill && depth > 0 && stack[depth - 1].kind == CascadeTarget && !stack[depth - 1].statesTraced && Tracing())
        {
            // The states and the shadow matrix's depth column the first caster of a cascade is drawn with, whether into
            // the atlas or the game's way, to tell the two apart
            stack[depth - 1].statesTraced = true;
            if (auto device = RageDirect3DDevice9::GetRuntimeDevice())
            {
                DWORD z = 0, zWrite = 0, zFunc = 0, blend = 0, op = 0, src = 0, dst = 0, mask = 0, scissor = 0;
                device->GetRenderState(D3DRS_ZENABLE, &z);
                device->GetRenderState(D3DRS_ZWRITEENABLE, &zWrite);
                device->GetRenderState(D3DRS_ZFUNC, &zFunc);
                device->GetRenderState(D3DRS_ALPHABLENDENABLE, &blend);
                device->GetRenderState(D3DRS_BLENDOP, &op);
                device->GetRenderState(D3DRS_SRCBLEND, &src);
                device->GetRenderState(D3DRS_DESTBLEND, &dst);
                device->GetRenderState(D3DRS_COLORWRITEENABLE, &mask);
                device->GetRenderState(D3DRS_SCISSORTESTENABLE, &scissor);
                float m[16]{};
                device->GetVertexShaderConstantF(60, m, 4);
                D3DVIEWPORT9 vp{};
                device->GetViewport(&vp);
                TraceEvent(std::format("first caster{}: z {} write {} func {}, blend {} op {} {} {}, mask {:#x}, scissor {}, viewport {} {} {}x{}; "
                    "c60-63 w {:.6g} {:.6g} {:.6g} {:.6g}, x {:.6g} {:.6g} {:.6g} {:.6g}",
                    stack[depth - 1].intoAtlas >= 0 ? std::format(" into quarter {}", stack[depth - 1].intoAtlas) : std::string(" the game's way"),
                    z, zWrite, zFunc, blend, op, src, dst, mask, scissor, vp.X, vp.Y, vp.Width, vp.Height,
                    m[3], m[7], m[11], m[15], m[0], m[4], m[8], m[12]));
            }
        }
        if (fill)
        {
            bFillPending = false;
            if (drop == Drop::Nothing && depth > 0 && stack[depth - 1].intoAtlas >= 0 && RealClear)
                if (auto device = RageDirect3DDevice9::GetRuntimeDevice())
                {
                    ClearQuarter(device, stack[depth - 1].intoAtlas, stack[depth - 1].divisor, 0xFFFFFFFF, 1.0f, 0);
                    if (Tracing())
                        TraceEvent(std::format("fill of quarter {} cleared to 1.0", stack[depth - 1].intoAtlas));
                    return true;
                }
        }
        if (drop == Drop::Nothing)
            return pSkipLightVolume && !pAfterDraw && pSkipLightVolume();
        dropped[stack[depth - 1].kind]++;
        return true;
    }

    inline HRESULT FinishDraw(HRESULT result)
    {
        if (auto after = pAfterDraw)
        {
            pAfterDraw = nullptr;
            after(result);
        }
        return result;
    }

    // Keep the original depth test, projection, parallax and vertex alpha.
    // Isolate RT0 and accumulate premultiplied colour and coverage. None of
    // the other G-buffer attachments may receive this extra draw.
    template<class Draw>
    void ReplayLayer(IDirect3DDevice9* device, IDirect3DSurface9* layer, Draw draw, uint32_t& replays, bool rgbOnly)
    {
        constexpr D3DRENDERSTATETYPE states[] = {
            D3DRS_COLORWRITEENABLE, D3DRS_SEPARATEALPHABLENDENABLE, D3DRS_SRCBLENDALPHA,
            D3DRS_DESTBLENDALPHA, D3DRS_BLENDOPALPHA, D3DRS_STENCILWRITEMASK, D3DRS_ZWRITEENABLE
        };
        // An early opaque draw may be covered by geometry drawn later.
        // Leave coverage clear so only the tagged receiver consumes its RGB.
        const DWORD values[] = { rgbOnly ? 7u : 15u,TRUE,D3DBLEND_ONE,D3DBLEND_INVSRCALPHA,D3DBLENDOP_ADD,0,FALSE };
        DWORD saved[std::size(states)]{};
        for (size_t i=0; i<std::size(states); ++i)
            if (FAILED(device->GetRenderState(states[i],&saved[i]))) return;
        D3DVIEWPORT9 vp{};
        RECT rect{};
        IDirect3DSurface9* rt[4]{};
        if (!RealSetViewport || !RealSetScissorRect || FAILED(device->GetViewport(&vp)) ||
            FAILED(device->GetScissorRect(&rect)) || FAILED(device->GetRenderTarget(0,&rt[0])) || !rt[0]) return;
        bool ready = true;
        for (DWORD i=1; i<4; ++i)
        {
            HRESULT hr = device->GetRenderTarget(i,&rt[i]);
            if (FAILED(hr) && hr != D3DERR_NOTFOUND) ready = false;
            if (rt[i] && FAILED(device->SetRenderTarget(i,nullptr))) ready = false;
        }
        if (ready && SUCCEEDED(device->SetRenderTarget(0,layer)))
        {
            ready = SUCCEEDED(RealSetViewport(device,&vp)) && SUCCEEDED(RealSetScissorRect(device,&rect));
            for (size_t i=0; ready && i<std::size(states); ++i)
                ready = SUCCEEDED(device->SetRenderState(states[i],values[i]));
            if (ready && SUCCEEDED(draw())) ++replays;
            for (size_t i=0; i<std::size(states); ++i) device->SetRenderState(states[i],saved[i]);
            device->SetRenderTarget(0,rt[0]);
            RealSetViewport(device,&vp);
            RealSetScissorRect(device,&rect);
        }
        for (DWORD i=1; i<4; ++i) if (rt[i]) device->SetRenderTarget(i,rt[i]);
        for (auto* surface : rt) if (surface) surface->Release();
    }

    // The fog copy precedes glass, LED batches, vehicle lenses and signal discs. Replay
    // the original shaded draw with its depth test, without changing scene depth.
    template<class Draw>
    void ReplayReflectionDraw(IDirect3DDevice9* device, D3DPRIMITIVETYPE type, Draw draw)
    {
        if (decalTarget || effectTarget)
        {
            const bool effects = effectTarget != nullptr;
            auto* layer = effects ? effectTarget : decalTarget;
            decalTarget = effectTarget = nullptr;
            const auto before = effects ? effectReplays : decalReplays;
            const bool rgbOnly = cameraAlbedo && !effects;
            cameraAlbedo = false;
            ReplayLayer(device,layer,draw,effects ? effectReplays : decalReplays,rgbOnly);
            if (rgbOnly && before != decalReplays) ++albedoReplays;
            if (effects && before == effectReplays) effectReplayFailed = true;
            return;
        }
        const bool glass = glassHistory != nullptr;
        const bool lens = lensHistory != nullptr;
        const bool siren = CoronaRender::sirenRun;
        auto* history = glass ? glassHistory : siren ? (pReflectionHistory ? pReflectionHistory(true) : nullptr) : lens ? lensHistory : tickerHistory;
        glassHistory = nullptr;
        lensHistory = nullptr;
        if (!history) return;
        const auto* target = CurrentTarget();
        if (!target || std::strcmp(target, "FullScreenCopy") != 0) return;
        DWORD zwrite = 0, blend = 0, src = 0, dst = 0, stencil = 0, depthTest = 0;
        if (FAILED(device->GetRenderState(D3DRS_ZWRITEENABLE, &zwrite)) ||
            FAILED(device->GetRenderState(D3DRS_ALPHABLENDENABLE, &blend)) || (!glass && !blend) ||
            FAILED(device->GetRenderState(D3DRS_SRCBLEND, &src)) ||
            FAILED(device->GetRenderState(D3DRS_DESTBLEND, &dst))) return;
        DWORD colourMask = 0, alphaTest = 0, stencilMask = 0;
        float tint[4]{};
        if (glass)
        {
            if (FAILED(device->GetRenderState(D3DRS_COLORWRITEENABLE, &colourMask)) ||
                FAILED(device->GetRenderState(D3DRS_ALPHATESTENABLE, &alphaTest)) ||
                FAILED(device->GetRenderState(D3DRS_ZENABLE, &depthTest)) || !depthTest ||
                FAILED(device->GetRenderState(D3DRS_STENCILENABLE, &stencil)) ||
                (stencil && FAILED(device->GetRenderState(D3DRS_STENCILWRITEMASK, &stencilMask))) ||
                FAILED(device->GetPixelShaderConstantF(204, tint, 1))) return;
        }
        else if (lens)
        {
            if (src != D3DBLEND_SRCALPHA || dst != D3DBLEND_INVSRCALPHA ||
                FAILED(device->GetRenderState(D3DRS_STENCILENABLE, &stencil)) || stencil ||
                FAILED(device->GetRenderState(D3DRS_ZENABLE, &depthTest)) || !depthTest) return;
        }
        else if (zwrite || src != D3DBLEND_ONE || dst != D3DBLEND_ONE) return;

        IDirect3DSurface9* saved = nullptr;
        if (FAILED(device->GetRenderTarget(0, &saved)) || !saved) return;
        D3DVIEWPORT9 viewport{};
        RECT rect{};
        D3DSURFACE_DESC from{}, to{};
        if (saved != history && SUCCEEDED(saved->GetDesc(&from)) && SUCCEEDED(history->GetDesc(&to)) &&
            from.Width == to.Width && from.Height == to.Height && from.MultiSampleType == to.MultiSampleType &&
            SUCCEEDED(device->GetViewport(&viewport)) && SUCCEEDED(device->GetScissorRect(&rect)) &&
            SUCCEEDED(device->SetRenderTarget(0, history)))
        {
            // Changing RT0 resets both, even for equal-sized targets.
            if (SUCCEEDED(RealSetViewport(device, &viewport)) && SUCCEEDED(RealSetScissorRect(device, &rect)) &&
                (!zwrite || SUCCEEDED(device->SetRenderState(D3DRS_ZWRITEENABLE, FALSE))))
            {
                HRESULT result = E_FAIL;
                if (glass)
                {
                    const float capture[] = { tint[0], tint[1], 16384.f, tint[3] };
                    if (SUCCEEDED(device->SetPixelShaderConstantF(204, capture, 1)) &&
                        SUCCEEDED(device->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE)) &&
                        SUCCEEDED(device->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE)) &&
                        (!stencil || SUCCEEDED(device->SetRenderState(D3DRS_STENCILWRITEMASK, 0))) &&
                        SUCCEEDED(device->SetRenderState(D3DRS_COLORWRITEENABLE, 15)))
                        result = draw();
                    if (stencil) device->SetRenderState(D3DRS_STENCILWRITEMASK, stencilMask);
                    device->SetRenderState(D3DRS_COLORWRITEENABLE, colourMask);
                    device->SetRenderState(D3DRS_ALPHATESTENABLE, alphaTest);
                    device->SetRenderState(D3DRS_ALPHABLENDENABLE, blend);
                    device->SetPixelShaderConstantF(204, tint, 1);
                }
                else result = draw();
                if (zwrite) device->SetRenderState(D3DRS_ZWRITEENABLE, zwrite);
                if (SUCCEEDED(result))
                {
                    if (glass) ++glassReplays;
                    else if (siren) ++sirenReplays;
                    else if (lens && type == D3DPT_TRIANGLEFAN) ++signalReplays;
                    else if (lens) ++lensReplays;
                    else ++tickerReplays;
                }
            }
            device->SetRenderTarget(0, saved);
            RealSetViewport(device, &viewport);
            RealSetScissorRect(device, &rect);
        }
        saved->Release();
    }

    HRESULT __stdcall DrawPrimitive(IDirect3DDevice9* device, D3DPRIMITIVETYPE type, UINT start, UINT count)
    {
        if (DropDraw(device))
        {
            if (depth > 0 && stack[depth - 1].kind == None &&
                pBufferedSpriteObserver && type == D3DPT_TRIANGLELIST)
                pBufferedSpriteObserver(device, 0, start, count * 3, count);
            return D3D_OK;
        }
        if (pDrawObserver)
            pDrawObserver(device, type, count);
        if (pBufferedSpriteObserver && type==D3DPT_TRIANGLELIST)
            pBufferedSpriteObserver(device,0,start,count*3,count);
        if (decalTarget || effectTarget || glassHistory || tickerHistory || lensHistory || CoronaRender::sirenRun) ReplayReflectionDraw(device, type, [&] { return RealDrawPrimitive(device, type, start, count); });
        return FinishDraw(RealDrawPrimitive(device, type, start, count));
    }

    HRESULT __stdcall DrawIndexedPrimitive(IDirect3DDevice9* device, D3DPRIMITIVETYPE type, INT base, UINT minIndex, UINT vertices, UINT start, UINT count)
    {
        if (pInstanceDraw && type == D3DPT_TRIANGLELIST)
            pInstanceDraw(device,base,minIndex,vertices,start,count);
        if (DropDraw(device))
        {
            if (depth > 0 && stack[depth - 1].kind == None &&
                pBufferedSpriteObserver && type == D3DPT_TRIANGLELIST)
                pBufferedSpriteObserver(device, base, minIndex, vertices, count);
            return D3D_OK;
        }
        if (pDrawObserver)
            pDrawObserver(device, type, count);
        // Later sprites can overwrite c12..15 before the target unlocks.
        // Read the inverse view once on the exterior geometry pass.
        if (depth > 0 && stack[depth - 1].environment && environmentLock != nLocks && pBeforeEnvironmentUnlock &&
            nDraws - stack[depth - 1].firstDraw <= 8 &&
            SUCCEEDED(device->GetVertexShaderConstantF(12, environmentInverse[0], 4)) &&
            std::abs(environmentInverse[2][2] + 1.f) < 0.001f)
            environmentLock = nLocks;
        if (pBufferedSpriteObserver && type==D3DPT_TRIANGLELIST)
            pBufferedSpriteObserver(device,base,minIndex,vertices,count);
        if (decalTarget || effectTarget || glassHistory || tickerHistory || lensHistory || CoronaRender::sirenRun) ReplayReflectionDraw(device, type, [&] { return RealDrawIndexedPrimitive(device, type, base, minIndex, vertices, start, count); });
        return FinishDraw(RealDrawIndexedPrimitive(device, type, base, minIndex, vertices, start, count));
    }

    HRESULT __stdcall DrawPrimitiveUP(IDirect3DDevice9* device, D3DPRIMITIVETYPE type, UINT count, const void* data, UINT stride)
    {
        if (DropDraw(device))
        {
            if (depth > 0 && stack[depth - 1].kind == None && pSpriteObserver)
            {
                if (type == D3DPT_TRIANGLELIST && count <= 65536)
                    pSpriteObserver(device,type, 0, count * 3, count, nullptr, D3DFMT_UNKNOWN, data, stride);
                else if ((type == D3DPT_TRIANGLESTRIP || type == D3DPT_TRIANGLEFAN) && count <= 65536)
                    pSpriteObserver(device,type, 0, count + 2, count, nullptr, D3DFMT_UNKNOWN, data, stride);
            }
            return D3D_OK;
        }
        if (pDrawObserver)
            pDrawObserver(device, type, count);
        if (pSpriteObserver && type == D3DPT_TRIANGLELIST && count <= 65536)
            pSpriteObserver(device,type,0,count*3,count,nullptr,D3DFMT_UNKNOWN,data,stride);
        if (pSpriteObserver && (type==D3DPT_TRIANGLESTRIP || type==D3DPT_TRIANGLEFAN) && count<=65536)
            pSpriteObserver(device,type,0,count+2,count,nullptr,D3DFMT_UNKNOWN,data,stride);
        if (decalTarget || effectTarget || glassHistory || tickerHistory || lensHistory || CoronaRender::sirenRun) ReplayReflectionDraw(device, type, [&] { return RealDrawPrimitiveUP(device, type, count, data, stride); });
        return FinishDraw(RealDrawPrimitiveUP(device, type, count, data, stride));
    }

    HRESULT __stdcall DrawIndexedPrimitiveUP(IDirect3DDevice9* device, D3DPRIMITIVETYPE type, UINT minIndex, UINT vertices, UINT count, const void* indices,
        D3DFORMAT format, const void* data, UINT stride)
    {
        if (DropDraw(device))
        {
            if (depth > 0 && stack[depth - 1].kind == None && pSpriteObserver &&
                (type == D3DPT_TRIANGLELIST || ((type == D3DPT_TRIANGLESTRIP || type == D3DPT_TRIANGLEFAN) && count <= 65536)) && indices)
                pSpriteObserver(device,type, minIndex, vertices, count, indices, format, data, stride);
            return D3D_OK;
        }
        if (pDrawObserver)
            pDrawObserver(device, type, count);
        if (pSpriteObserver && (type == D3DPT_TRIANGLELIST || ((type==D3DPT_TRIANGLESTRIP || type==D3DPT_TRIANGLEFAN) && count<=65536)) && indices)
            pSpriteObserver(device,type,minIndex,vertices,count,indices,format,data,stride);
        if (decalTarget || effectTarget || glassHistory || tickerHistory || lensHistory || CoronaRender::sirenRun) ReplayReflectionDraw(device, type, [&] { return RealDrawIndexedPrimitiveUP(device, type, minIndex, vertices, count, indices, format, data, stride); });
        return FinishDraw(RealDrawIndexedPrimitiveUP(device, type, minIndex, vertices, count, indices, format, data, stride));
    }

    HRESULT __stdcall Clear(IDirect3DDevice9* device, DWORD count, const D3DRECT* rects, DWORD flags, D3DCOLOR colour, float z, DWORD stencil)
    {
        if (Tracing())
            TraceEvent(std::format("clear flags {:#x}, {} rects, colour {:#010x}, z {}{}", flags, count, colour, z, drop == Drop::Everything ? " (left out)" : ""));
        if (drop == Drop::Everything)
            return D3D_OK;
        if (count == 0 && depth > 0 && stack[depth - 1].intoAtlas >= 0)
        {
            HRESULT result = D3D_OK;
            // The depth all over: the other quarters' depth is never read again, and a clear of a whole surface is a
            // fast one (one of a rectangle of the big buffer took the cascades about as long as the copy it saves)
            if (DWORD depthFlags = flags & (D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL))
            {
                D3DVIEWPORT9 saved{}, whole{ 0, 0, cascadeSide * 4, cascadeSide, 0.0f, 1.0f };
                DWORD scissor = FALSE;
                device->GetViewport(&saved);
                device->GetRenderState(D3DRS_SCISSORTESTENABLE, &scissor);
                RealSetViewport(device, &whole);
                device->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
                result = RealClear(device, 0, nullptr, depthFlags, colour, z, stencil);
                device->SetRenderState(D3DRS_SCISSORTESTENABLE, scissor);
                RealSetViewport(device, &saved);
            }
            if (flags & D3DCLEAR_TARGET)
            {
                ClearQuarter(device, stack[depth - 1].intoAtlas, stack[depth - 1].divisor, colour, z, stencil);
            }
            return result;
        }
        return RealClear(device, count, rects, flags, colour, z, stencil);
    }

    HRESULT __stdcall SetScissorRect(IDirect3DDevice9* device, const RECT* rect)
    {
        if (rect && Tracing())
            TraceEvent(std::format("scissor {} {} {} {}", rect->left, rect->top, rect->right, rect->bottom));
        // A cascade's own scissor, moved to its quarter like its viewport
        if (rect && depth > 0 && stack[depth - 1].intoAtlas >= 0 && rect->right <= LONG(cascadeSide) && rect->bottom <= LONG(cascadeSide))
        {
            // (and to its corner, scaled down, at FarCascadesResolution)
            LONG n = stack[depth - 1].divisor, x = LONG(stack[depth - 1].intoAtlas) * LONG(cascadeSide);
            RECT moved{ x + rect->left / n, rect->top / n, x + (rect->right + n - 1) / n, (rect->bottom + n - 1) / n };
            return RealSetScissorRect(device, &moved);
        }
        return RealSetScissorRect(device, rect);
    }

    bool CopyReadback(IDirect3DDevice9* device, IDirect3DSurface9* source, IDirect3DSurface9* staging)
    {
        // Staging is owned by the observer, so this copy must not be dropped
        // or reported as a host texture write.
        if (RealStretchRect && device == RageDirect3DDevice9::GetRuntimeDevice())
            return SUCCEEDED(RealStretchRect(device,source,nullptr,staging,nullptr,D3DTEXF_NONE));
        return drop != Drop::Everything && SUCCEEDED(device->StretchRect(source,nullptr,staging,nullptr,D3DTEXF_NONE));
    }

    void SurfaceWritten(IDirect3DSurface9* target)
    {
        if (!pTextureWritten || !target || !pWatchTextureWrites || !pWatchTextureWrites()) return;
        IDirect3DTexture9* texture = nullptr;
        if (SUCCEEDED(target->GetContainer(__uuidof(IDirect3DTexture9),reinterpret_cast<void**>(&texture))) && texture)
        {
            pTextureWritten(texture);
            texture->Release();
        }
    }

    HRESULT(__stdcall* RealUpdateSurface)(IDirect3DDevice9*, IDirect3DSurface9*, const RECT*, IDirect3DSurface9*, const POINT*) = nullptr;
    HRESULT(__stdcall* RealUpdateTexture)(IDirect3DDevice9*, IDirect3DBaseTexture9*, IDirect3DBaseTexture9*) = nullptr;

    HRESULT __stdcall UpdateSurface(IDirect3DDevice9* device, IDirect3DSurface9* from, const RECT* area,
        IDirect3DSurface9* to, const POINT* origin)
    {
        const auto hr = RealUpdateSurface(device, from, area, to, origin);
        if (SUCCEEDED(hr)) SurfaceWritten(to);
        return hr;
    }

    HRESULT __stdcall UpdateTexture(IDirect3DDevice9* device, IDirect3DBaseTexture9* from, IDirect3DBaseTexture9* to)
    {
        const auto hr = RealUpdateTexture(device, from, to);
        if (SUCCEEDED(hr) && pTextureWritten) pTextureWritten(to);
        return hr;
    }

    HRESULT __stdcall StretchRect(IDirect3DDevice9* device, IDirect3DSurface9* source, const RECT* sourceRect, IDirect3DSurface9* target, const RECT* targetRect,
        D3DTEXTUREFILTERTYPE filter)
    {
        if (Tracing())
        {
            D3DSURFACE_DESC from{}, to{};
            if (source)
                source->GetDesc(&from);
            if (target)
                target->GetDesc(&to);
            TraceEvent(std::format("stretch {}x{} -> {}x{}{}", from.Width, from.Height, to.Width, to.Height, drop == Drop::Everything ? " (left out)" : ""));
        }
        if (drop == Drop::Everything) return D3D_OK;
        const auto hr = RealStretchRect(device, source, sourceRect, target, targetRect, filter);
        if (SUCCEEDED(hr)) SurfaceWritten(target);
        return hr;
    }

    HRESULT __stdcall ColorFill(IDirect3DDevice9* device, IDirect3DSurface9* surface, const RECT* rect, D3DCOLOR colour)
    {
        if (drop == Drop::Everything) return D3D_OK;
        const auto hr = RealColorFill(device, surface, rect, colour);
        if (SUCCEEDED(hr)) SurfaceWritten(surface);
        return hr;
    }

    HRESULT __stdcall SetViewport(IDirect3DDevice9* device, const D3DVIEWPORT9* viewport)
    {
        ++nViewports;
        if (viewport && Tracing())
            TraceEvent(std::format("viewport {} {} {}x{}", viewport->X, viewport->Y, viewport->Width, viewport->Height));
        // The cascade's viewport, moved to its quarter of the atlas
        if (viewport && depth > 0 && stack[depth - 1].intoAtlas >= 0 && viewport->X == 0 && viewport->Y == 0 && viewport->Width == cascadeSide
            && viewport->Height == cascadeSide)
        {
            D3DVIEWPORT9 quarter = *viewport;
            quarter.X = DWORD(stack[depth - 1].intoAtlas) * cascadeSide;
            quarter.Width = quarter.Height = cascadeSide / stack[depth - 1].divisor;
            return RealSetViewport(device, &quarter);
        }
        return RealSetViewport(device, viewport);
    }

    bool Install()
    {
        auto device = RageDirect3DDevice9::GetRuntimeDevice();
        auto factory = rage::grcTextureFactory::g_pTextureFactory ? rage::grcTextureFactoryPC::GetInstance() : nullptr;
        if (!device || !factory)
            return false;
        auto vft = *reinterpret_cast<void***>(factory);
        PatchVTable(vft, 15, pfnLock, reinterpret_cast<LockFn>(&LockTarget));
        PatchVTable(vft, 16, pfnUnlock, reinterpret_cast<UnlockFn>(&UnlockTarget));
        bLockHooked = true;
        auto vtable = *reinterpret_cast<void***>(device);
        PatchVTable(vtable, 30, RealUpdateSurface, &UpdateSurface);
        PatchVTable(vtable, 31, RealUpdateTexture, &UpdateTexture);
        PatchVTable(vtable, 34, RealStretchRect, &StretchRect);
        PatchVTable(vtable, 35, RealColorFill, &ColorFill);
        PatchVTable(vtable, 43, RealClear, &Clear);
        PatchVTable(vtable, 47, RealSetViewport, &SetViewport);
        PatchVTable(vtable, 75, RealSetScissorRect, &SetScissorRect);
        PatchVTable(vtable, 81, RealDrawPrimitive, &DrawPrimitive);
        PatchVTable(vtable, 82, RealDrawIndexedPrimitive, &DrawIndexedPrimitive);
        PatchVTable(vtable, 83, RealDrawPrimitiveUP, &DrawPrimitiveUP);
        PatchVTable(vtable, 84, RealDrawIndexedPrimitiveUP, &DrawIndexedPrimitiveUP);
        return true;
    }
}

namespace RenderSkip
{
    const char* CurrentTarget()
    {
        if (!bLockHooked)
            return nullptr;
        if (depth == 0 || !stack[depth - 1].target)
            return "";
        auto name = stack[depth - 1].target->mName;
        return name ? name : "unnamed";
    }

    uint32_t LockCount()
    {
        return nLocks;
    }

    uint32_t ViewportCount()
    {
        return nViewports;
    }

    uint32_t DrawCount()
    {
        return nDraws;
    }

    bool DropsDraws()
    {
        return drop != Drop::Nothing;
    }

    // In the reflections' own passes the water is drawn into them, or dropped with them: not the water seen
    void BeginWaterQuery()
    {
        DropStaleWaterQueries();
        if (!bWaterReflectionWhenSeen || bWaterQueriesFailed || bWaterQueryOpen || !bLockHooked)
            return;
        for (int i = 0; i < depth; ++i)
            if (stack[i].kind == WaterReflection || stack[i].kind == ReflectionMap)
                return;
        auto device = RageDirect3DDevice9::GetRuntimeDevice();
        const uint32_t frame = TemporalAA::SceneFrame;
        if (!device || !frame)
            return;
        auto* w = &waterQueries[waterSlot];
        if (w->frame != frame)
        {
            PollWaterQueries();
            waterSlot = (waterSlot + 1) % WaterQueryFrames;
            w = &waterQueries[waterSlot];
            if (w->pending)
                nWaterLost++;
            w->issued = 0;
            w->pending = false;
            w->frame = frame;
        }
        if (w->issued >= WaterQueriesPerFrame)
            return;
        auto& query = w->queries[w->issued];
        if (!query && FAILED(device->CreateQuery(D3DQUERYTYPE_OCCLUSION, &query)))
        {
            query = nullptr;
            bWaterQueriesFailed = true;  // no occlusion queries on this device: the reflection is drawn as the game says
            return;
        }
        query->Issue(D3DISSUE_BEGIN);
        bWaterQueryOpen = true;
    }

    void EndWaterQuery()
    {
        if (!bWaterQueryOpen)
            return;
        bWaterQueryOpen = false;
        auto& w = waterQueries[waterSlot];
        w.queries[w.issued++]->Issue(D3DISSUE_END);
        w.pending = true;
        nWaterQueries++;
    }

    bool ShouldCaptureWater()
    {
        DropStaleWaterQueries();
        if (!bWaterReflectionWhenSeen || bWaterQueriesFailed || !bLockHooked) return true;
        const uint32_t frame = TemporalAA::SceneFrame;
        if (waterQueries[waterSlot].frame != frame) PollWaterQueries();
        const auto seen = WaterPixelsSeen();
        if (seen >= 0)
        {
            firstWaterCaptureQuery = ~0u;
            return seen > 0;
        }
        // Keep drawing native water while the first query is in flight.
        // Fall back to the mask if the driver never supplies a result.
        if (firstWaterCaptureQuery == ~0u) firstWaterCaptureQuery = frame;
        return frame - firstWaterCaptureQuery >= WaterAnswerMaxAge;
    }

    int64_t WaterPixelsSeen()
    {
        const uint32_t frame = TemporalAA::SceneFrame;
        if (waterAnswerFrame == ~0u || frame - waterAnswerFrame > WaterAnswerMaxAge)
            return -1;
        return int64_t(waterAnswerPixels);
    }

    float SunElevation()
    {
        if (nSunDirectionIdx == SIZE_MAX)
            return NAN;
        const auto& sun = rage::grmShaderInfo::getShaderParamData(nSunDirectionIdx);
        float length = std::sqrt(sun[0] * sun[0] + sun[1] * sun[1] + sun[2] * sun[2]);
        if (!(length > 0.5f))
            return NAN;
        return std::asin(std::clamp(sun[1] / length, -1.0f, 1.0f)) * 57.29578f;
    }

    bool SunIsLow()
    {
        return IsNight();
    }

    bool SunShadowsDrawn()
    {
        // cascadeFrame moves on only past CascadeDrop's night check
        return cascadeFrame != ~0u && TemporalAA::SceneFrame - cascadeFrame <= 3;
    }

    // The same with the sun up: with SunShadowsAtNight the cascades are drawn at night too, the moon's
    bool SunShadowsDrawnByDay()
    {
        return SunShadowsDrawn() && !bCascadeAtNight;
    }
}

class RenderSkipFeature
{
public:
    RenderSkipFeature()
    {
        using namespace RenderSkip;

        FusionFix::onInitEventAsync() += []()
        {
            CIniReader iniReader("");
            bCascadesAtNight = iniReader.ReadInteger("PERFORMANCE", "SunShadowsAtNight", 1) != 0;
            bReflectionsHalfRate = iniReader.ReadInteger("PERFORMANCE", "ReflectionsHalfRate", 1) != 0;
            bWaterReflectionWhenSeen = iniReader.ReadInteger("PERFORMANCE", "WaterReflectionWhenSeen", 1) != 0;
            bFarCascadesHalfRate = iniReader.ReadInteger("PERFORMANCE", "FarCascadesHalfRate", 1) != 0;
            bMidCascadeHalfRate = iniReader.ReadInteger("PERFORMANCE", "MidCascadeHalfRate", 0) != 0;
            bTrace = iniReader.ReadInteger("DEBUG", "RenderSkipTrace", 0) != 0;
            bSkipRage3D = iniReader.ReadInteger("DEBUG", "RayTracingSkipRage3D", 0) != 0;
            CoronaRender::pPassDropped = &DropsDraws;
            fSunLowBelow = iniReader.ReadFloat("PERFORMANCE", "SunShadowsMinElevation", 8.0f);
            // At init: the hook that fills the parameters walks the same vector
            nSunDirectionIdx = rage::grmShaderInfo::registerShaderParam("gta_atmoscatt_clouds.fxc", "SunDirection");
            // The game camera, where the procedural generator measures from too (movss xmm2, [0x128e340] in CE 0xc09440)
            if (auto camera = hook::pattern("F3 0F 10 05 ? ? ? ? F3 0F 10 15 ? ? ? ? F3 0F 10 0D ? ? ? ? 56 8B 75 0C"); !camera.empty())
                pCamera = *camera.get_first<float*>(12);
            bMatrixTrace = iniReader.ReadInteger("DEBUG", "CascadeMatrixTrace", 0) != 0;
            // Ctrl+Shift+F10 (IniReload). Half rate cascades turned on in game without the hooks below (put in when one
            // of them is on at startup) take turns only while the camera keeps still.
            IniReload::Add([](CIniReader& ini)
            {
                bCascadesAtNight = ini.ReadInteger("PERFORMANCE", "SunShadowsAtNight", 1) != 0;
                bReflectionsHalfRate = ini.ReadInteger("PERFORMANCE", "ReflectionsHalfRate", 1) != 0;
                bWaterReflectionWhenSeen = ini.ReadInteger("PERFORMANCE", "WaterReflectionWhenSeen", 1) != 0;
                bFarCascadesHalfRate = ini.ReadInteger("PERFORMANCE", "FarCascadesHalfRate", 1) != 0;
                bMidCascadeHalfRate = ini.ReadInteger("PERFORMANCE", "MidCascadeHalfRate", 0) != 0;
                bSkipRage3D = ini.ReadInteger("DEBUG", "RayTracingSkipRage3D", 0) != 0;
                fSunLowBelow = ini.ReadFloat("PERFORMANCE", "SunShadowsMinElevation", 8.0f);
                nFarDivisor = uint32_t(std::max(1, ini.ReadInteger("SHADOWS", "FarCascadesResolution", 2)));
            });

            bCascadesIntoAtlas = iniReader.ReadInteger("SHADOWS", "CascadesIntoAtlas", 1) != 0;
            nFarDivisor = uint32_t(std::max(1, iniReader.ReadInteger("SHADOWS", "FarCascadesResolution", 2)));

            // The matrix as CE 0x92dd20 hands it to its global (CE 0x92dd5d: eax the matrix, push eax), called from the
            // setter of the shaders' cascades (CE 0x92d856 returned to, esi the frame's copy there) and from each cascade's
            // own callback (CE 0x92e04f returned to, its index the callback's first argument)
            auto matrix = hook::pattern("50 FF 35 ? ? ? ? E8 ? ? ? ? 83 C4 18 8B E5 5D C3");
            auto setter = hook::pattern("56 FF 35 ? ? ? ? E8 ? ? ? ? 8D 46 10 50 FF 35");
            auto cascadeMatrix = hook::pattern("F3 0F 11 04 24 50 56 E8 ? ? ? ? 83 C4 0C 5E");
            auto fill = hook::pattern("51 56 6A 07 6A 01 51 C7 04 24 00 00 80 3F 6A 01 6A 00 6A 00 E8");
            bool follow = (bFarCascadesHalfRate || bMidCascadeHalfRate) && !setter.empty();
            if (cascadeMatrix.empty() || fill.empty())
                bCascadesIntoAtlas = false;
            if (matrix.empty() || (!follow && !bCascadesIntoAtlas))
            {
                bCascadesIntoAtlas = false;
                return;
            }
            if (follow)
                setterReturn = reinterpret_cast<uintptr_t>(setter.get_first(0));
            if (bCascadesIntoAtlas)
                cascadeMatrixReturn = reinterpret_cast<uintptr_t>(cascadeMatrix.get_first(12));
            static auto MatrixHook = safetyhook::create_mid(matrix.get_first(0), [](SafetyHookContext& regs)
            {
                uintptr_t from = *(uintptr_t*)(regs.ebp + 4);
                if (from == setterReturn)
                {
                    memcpy(caughtMatrix, (const void*)regs.eax, sizeof(caughtMatrix));
                    matrixCaught = true;
                }
                else if (from == cascadeMatrixReturn)
                {
                    int32_t index = *(int32_t*)(*(uintptr_t*)regs.ebp + 8);
                    if (index >= 0 && index < 4)
                    {
                        pendingIntoAtlas[index] = IntoAtlasReady();
                        if (pendingIntoAtlas[index])
                            MatrixForAtlas((float*)regs.eax);
                    }
                }
            });
            if (follow)
            {
                static auto SetterHook = safetyhook::create_mid(setter.get_first(0), [](SafetyHookContext& regs)
                {
                    FollowCascades((float*)regs.esi);
                });
                bFollow = true;
            }
            // Right after the fit (CE 0x928bb2, xor esi, esi) and its copies (CE 0x928a90: index [0x1174790], copies at
            // 0x11a1c50); without them the far cascades are drawn whole
            auto fitCopy = hook::pattern("8B 0D ? ? ? ? 69 C9 70 02 00 00 81 C1 ? ? ? ? 51 8D 41 60 C7 04 24 00 00 00 00 50 51 E8");
            auto afterFit = hook::pattern("83 C4 08 E8 ? ? ? ? 33 F6 89 74 24 10 EB");
            if (bCascadesIntoAtlas && !fitCopy.empty() && !afterFit.empty())
            {
                pFitIndex = *fitCopy.get_first<const uint32_t*>(2);
                frameCopies = *fitCopy.get_first<uintptr_t>(14);
                static auto FitHook = safetyhook::create_mid(afterFit.get_first(8), [](SafetyHookContext&) { ShrinkCascades(); });
                bShrinkHooked = true;
            }
            if (bCascadesIntoAtlas)
            {
                static auto FillHook = safetyhook::create_mid(fill.get_first(0), [](SafetyHookContext&)
                {
                    bFillPending = true;
                });
            }
        };

        // The atlas's depth buffer goes with the device's other default-pool resources; the targets are found anew
        FusionFix::onBeforeReset() += []()
        {
            if (atlasDepth)
                atlasDepth->Release();
            atlasDepth = nullptr;
            atlasTarget = nullptr;
            for (auto& p : pendingIntoAtlas)
                p = false;
            for (auto& divisor : wholeClears)
                divisor = 0;
        };

        FusionFix::onGameInitEvent() += []()
        {
            if (bCascadesAtNight && !bReflectionsHalfRate && !bWaterReflectionWhenSeen && !bFarCascadesHalfRate && !bMidCascadeHalfRate && !bCascadesIntoAtlas && !bTrace)
                return;
            bool installed = Install();
            FusionLog::Write("RenderSkip", "Settings", "%s: cascades %s, the far ones by day %s, reflections %s, the water's %s\n",
                installed ? "in place" : "no device or texture factory yet, nothing is left out",
                bCascadesAtNight ? "drawn at night" : fSunLowBelow > -90.0f ? "not drawn while the sun is low" : "not drawn from 22:00 to 05:00",
                bFarCascadesHalfRate ? (bFollow ? "in turns, following the camera" : "in turns while the camera keeps still") : "every frame",
                bReflectionsHalfRate ? "every other frame" : "every frame",
                bWaterReflectionWhenSeen ? "only while water is seen" : "whenever the game draws it");
            FusionLog::Write("RenderSkip", "Settings", "cascades %s, the farthest at 1/%u of the side\n",
                bCascadesIntoAtlas ? "drawn straight into the atlas" : "copied into the atlas", DivisorFor(3));
        };

        // The queries are not kept over a reset (released on the render thread)
        FusionFix::onBeforeReset() += []()
        {
            bWaterQueriesStale = true;
        };

        // A trace starts some 20 seconds into the game; and every 3600 frames, what was left out
        FusionFix::onGameProcessEvent() += []()
        {
            static uint32_t frames = 0;
            ++frames;
            // In a frame the cascades are drawn in: a save is loaded at night before the clock is set to day, so with
            // CascadesIntoAtlas it waits for them however long it takes, otherwise until frame 6000
            if (bTrace && !traceFrom && frames >= 1200 && (cascadeFrame + 2 >= TemporalAA::SceneFrame || (!bCascadesIntoAtlas && frames >= 6000)))
            {
                traceFrom = TemporalAA::SceneFrame + 2;
                traceUntil = traceFrom + 2;
            }
            if (bMatrixTrace && bFollow && frames == 1200)
                matrixTraceFrom = passSeq + 2;
            // The sun's height at each hour of the game's clock, to set SunShadowsMinElevation by
            static int lastHour = -1;
            if (CClock::ms_nGameClockHours && CClock::GetHours() != lastHour)
            {
                lastHour = CClock::GetHours();
                float elevation = SunElevation();
                if (!std::isnan(elevation))
                    FusionLog::Write("RenderSkip", "Sun", "%02d:00 the sun %.1f degrees above the horizon, its shadows %s\n", lastHour, elevation,
                        IsNight() ? "left out" : "drawn");
            }
            if (frames % 3600)
                return;
            std::string text;
            for (int i = 0; i < 3; i++)
                if (farCascades[i].skipped || farCascades[i].kept)
                    text += std::format("cascade {}: {} frames left out, {} drawn; ", i + 2, farCascades[i].skipped, farCascades[i].kept);
            for (int i = 0; i < 3; i++)
                farCascades[i].skipped = farCascades[i].kept = 0;
            if (bFollow)
                text += std::format("cascades left out matched to their matrix: {}, off more than {} texels or {} m: {} (worst {:.1f} texels, {:.3f} m); ",
                    folded, FoldTexels, FoldDepth, misses, largestTexels, largestDepth);
            folded = misses = 0;
            largestTexels = largestDepth = 0.0f;
            if (intoAtlas || intoAtlasFailed)
                text += std::format("cascades drawn into the atlas: {}{}; ", intoAtlas, intoAtlasFailed ? ", then could not bind it and stopped" : "");
            if (shrunk || shrinkMisses)
                text += std::format("far cascade read in its quarter's corner: {}{}; ", shrunk,
                    shrinkMisses ? std::format(", {} with no bound at the edge (then drawn whole)", shrinkMisses) : std::string());
            intoAtlas = shrunk = shrinkMisses = 0;
            for (int kind = CascadeTarget; kind < Kinds; kind++)
                if (dropped[kind] || halfRates[kind].skipped || halfRates[kind].kept)
                    text += std::format("{}: {} calls left out, {} frames left out, {} drawn; ", KindNames[kind], dropped[kind],
                        halfRates[kind].skipped, halfRates[kind].kept);
            if (nWaterQueries || nWaterUnseenFrames || nWaterSeenFrames || nWaterUnknownFrames)
                text += std::format("the water's reflection: {} frames left out with no water seen, {} drawn with water seen ({:.0f} pixels of it on average), "
                    "{} with none known; water draws measured {}, answers lost {}{}; ",
                    nWaterUnseenFrames, nWaterSeenFrames, nWaterSeenFrames ? double(waterPixelsSum) / nWaterSeenFrames : 0.0,
                    nWaterUnknownFrames, nWaterQueries, nWaterLost, bWaterQueriesFailed ? " (no occlusion queries on this device)" : "");
            nWaterUnseenFrames = nWaterSeenFrames = nWaterUnknownFrames = nWaterQueries = nWaterLost = 0;
            waterPixelsSum = 0;
            if (!text.empty())
                FusionLog::WriteText("RenderSkip", "Stats", text);
            for (int kind = 0; kind < Kinds; kind++)
            {
                dropped[kind] = 0;
                halfRates[kind].skipped = halfRates[kind].kept = 0;
            }
        };
    }
} RenderSkipFeature;
