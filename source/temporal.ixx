module;

#include <common.hxx>
#include <initializer_list>
#include <limits>
#include <optional>
#include <raytracing_scene_protocol.hpp>
#include <vehicle_motion.hpp>
#include "renderer/draw_binding.hpp"
#include "renderer/temporal_filter.hpp"
#include "renderer/frame_pacing.hpp"
#include "renderer/caster_motion.hpp"
#include "frame_clock.hpp"
#include "resources/temporal/TemporalIds.h"
#include "FusionLog.hpp"

export module temporal;

import common;
import comvars;
import coronas;
import d3dx9_43;
import screenquad;
import shaderidentity;
import postfxstate;
import framegeneration;
import hdr;
import renderscale;
import settings;
import timecycext;
import upscaler;
import vtablepatch;
import inireload;

#ifndef SAFE_RELEASE
#define SAFE_RELEASE(p) { if (p) { (p)->Release(); (p)=NULL; } }
#endif

// Temporal anti-aliasing for the scene.
//
// - The projection of the main camera viewport is offset by a sub-pixel Halton sequence every frame.
//   Render phases copy the whole grcViewport, so the jitter reaches every scene pass, and the render
//   thread reads it back from the projection it actually rendered with.
// - Motion vectors: camera motion is reprojected from the depth buffer. Moving entities (peds,
//   vehicles, objects) are wrapped with draw list markers while the G-buffer render list is built; their
//   draws are captured on the render thread and drawn again after the G-buffer pass with the world
//   matrix and bones of the previous frame.
// - Motion vectors and the depth used by the resolve, DLAA and FSR are taken right after the G-buffer
//   pass, before glass and other transparent geometry is drawn: through a window they describe what is
//   behind it, which is also what the color mostly shows. Depth taken later would describe the glass,
//   and reprojecting the scene behind it with that depth smears it.
// - Particles, glass and other transparent geometry have no motion vectors of their own. The luminance of
//   the scene is copied right after the fog pass, which comes after water and before transparent geometry
//   and visual effects; where the final scene differs from it, the resolve and FSR follow the current
//   frame more (reactive mask).
// - The resolve runs on the HDR scene before the game's post processing downsamples it for bloom and
//   exposure (bloom from the jittered scene would jitter), and so before depth of field and tone mapping.
//   DLAA and FSR replace it when they are available (see upscaler.ixx), with the same jitter and motion
//   vectors.
// - The rain has no motion vectors either, and the streaks of a whole screen of it smeared or vanished. It's drawn
//   into a copy of the scene instead, and what it changed there is added to the picture after the resolve, DLAA or
//   FSR (see RenderRain).
// - What reads the depth after the resolve, or samples it at a few points, sees the jitter in it: on edges it flips
//   between the near and the far surface. Depth of field, sun shafts and the coronas' occlusion read a depth averaged
//   over the jitter instead (see StabilizeDepth).

namespace TemporalMath
{
    struct Matrix
    {
        double m[4][4]{};

        bool operator==(const Matrix&) const = default;

        static Matrix Identity()
        {
            Matrix r;
            for (int i = 0; i < 4; ++i)
                r.m[i][i] = 1.0;
            return r;
        }

        static Matrix From(const float(&f)[4][4])
        {
            Matrix r;
            for (int i = 0; i < 4; ++i)
                for (int j = 0; j < 4; ++j)
                    r.m[i][j] = f[i][j];
            return r;
        }

        void To(float* f) const
        {
            for (int i = 0; i < 4; ++i)
                for (int j = 0; j < 4; ++j)
                    f[i * 4 + j] = static_cast<float>(m[i][j]);
        }

        Matrix operator*(const Matrix& b) const
        {
            Matrix r;
            for (int i = 0; i < 4; ++i)
                for (int j = 0; j < 4; ++j)
                    r.m[i][j] = m[i][0] * b.m[0][j] + m[i][1] * b.m[1][j] + m[i][2] * b.m[2][j] + m[i][3] * b.m[3][j];
            return r;
        }

        bool FitsShader() const
        {
            for (const auto& row : m)
                for (double value : row)
                    if (!(std::abs(value) <= (std::numeric_limits<float>::max)())) return false;
            return true;
        }

        bool TryInverse(Matrix& r) const
        {
            // Gauss-Jordan with partial pivoting
            Matrix a = *this;
            r = Identity();
            for (int c = 0; c < 4; ++c)
            {
                int pivot = c;
                for (int i = c + 1; i < 4; ++i)
                    if (std::abs(a.m[i][c]) > std::abs(a.m[pivot][c]))
                        pivot = i;
                if (!std::isfinite(a.m[pivot][c]) || std::abs(a.m[pivot][c]) < 1e-12)
                    return false;
                std::swap(a.m[c], a.m[pivot]);
                std::swap(r.m[c], r.m[pivot]);
                double inv = 1.0 / a.m[c][c];
                for (int j = 0; j < 4; ++j)
                {
                    a.m[c][j] *= inv;
                    r.m[c][j] *= inv;
                }
                for (int i = 0; i < 4; ++i)
                {
                    if (i == c)
                        continue;
                    double f = a.m[i][c];
                    for (int j = 0; j < 4; ++j)
                    {
                        a.m[i][j] -= f * a.m[c][j];
                        r.m[i][j] -= f * r.m[c][j];
                    }
                }
            }
            return r.FitsShader();
        }
    };
}

export namespace TemporalAA
{
    enum class Mode
    {
        Off, TAA, DLAA, FSR
    };

    // The pre-motion callback saves its own device state only if it draws grass.
    // Its depth reaches motion, DLAA and FSR. The optional target is borrowed for
    // this OnSceneEnd only and reported back on a successful log-depth write.
    inline IDirect3DSurface9* (*OnGBufferBeforeMotion)(IDirect3DDevice9* device) = nullptr;
    // Game thread, as the camera scene's G-buffer list is closed: commands appended here run in the pass, after its
    // entities and before the end above (Far Prop Instancing draws its batches there, so they reach the depth and motion)
    inline void (*AppendBeforeSceneEnd)() = nullptr;
    // The post-motion callback shares a snapshot of geometry, targets and sampler zero.
    // All surfaces are borrowed. A failed camera draw leaves motion null.
    inline void (*OnGBufferEnd)(IDirect3DDevice9* device, IDirect3DSurface9* writtenDepth,
        IDirect3DSurface9* motion, SavedFrameTargets& targets) = nullptr;
    // Marks the motion vectors' passes for the PostFx profiler (begin, then end), when it is set.
    inline void (*ProfileMotion)(IDirect3DDevice9* device, bool begin) = nullptr;

    struct FrameCamera
    {
        TemporalMath::Matrix View;
        TemporalMath::Matrix InverseView;
        RenderScene::CameraBasis Basis;
        TemporalMath::Matrix Projection;        // as rendered, jittered
        TemporalMath::Matrix ProjectionNoJitter;
        TemporalMath::Matrix ViewProjectionNoJitter;
        float JitterNdc[2]{};                   // P[2][0] and P[2][1] minus their unjittered values
        float JitterPixels[2]{};                // how far the rendered content moved, in pixels (y down)
        float Near = 0.0f;
        float Far = 0.0f;
        float LogDepthRange = 0.0f;
        float FovY = 0.0f;                      // radians
        int32_t Width = 0;
        int32_t Height = 0;
        uint32_t Frame = 0;
        bool Valid = false;
        bool Cut = false;
    };

    // Filled on the render thread when the G-buffer pass starts
    FrameCamera CurrentCamera;
    FrameCamera PreviousCamera;
    RenderScene::CameraHistory CameraHistory;

    // A cut starts a new shot. All motion consumers use the current
    // camera on that first frame, even when the previous matrix is valid.
    const FrameCamera& MotionCamera()
    {
        return PreviousCamera.Valid && !CurrentCamera.Cut ? PreviousCamera : CurrentCamera;
    }

    // A cut also uses the current camera for both projections. Compare
    // without jitter and without an epsilon so slow pans keep their motion.
    bool StationaryCamera()
    {
        const auto& previous = MotionCamera();
        return &previous == &CurrentCamera || previous.ViewProjectionNoJitter == CurrentCamera.ViewProjectionNoJitter;
    }

    // Current and previous poses share one origin. Compose in double before uploading
    // floats so that the motion shader never subtracts large world translations.
    void MotionProjections(float* eye, float* current, float* previous, float* jittered = nullptr)
    {
        const auto& world = CurrentCamera.InverseView;
        auto origin = TemporalMath::Matrix::Identity();
        for (int i = 0; i < 3; ++i)
        {
            eye[i] = static_cast<float>(world.m[3][i]);
            origin.m[3][i] = eye[i];
        }
        (origin * CurrentCamera.ViewProjectionNoJitter).To(current);
        if (StationaryCamera()) std::copy_n(current,16,previous);
        else (origin * MotionCamera().ViewProjectionNoJitter).To(previous);
        if (jittered)
            (origin * CurrentCamera.View * CurrentCamera.Projection).To(jittered);
    }

    // Render thread frame counter, advanced once per scene
    uint32_t SceneFrame = 0;

    bool CanReproject(uint32_t written)
    {
        return written != 0 && CurrentCamera.Valid && !CurrentCamera.Cut && PreviousCamera.Frame == written;
    }

    // Player mesh silhouette shadow map atlas (1024x512 R32F = 8 tiles of 256x256, 1 tile per local/filler light).
    struct PlayerShadowTileRequest
    {
        float LightPos[3]{};
        float PlayerCentre[3]{};
        float PlayerRadius = 1.15f;
        float OutRow0[4]{};       // world -> tile U (divide by w)
        float OutRow1[4]{};       // world -> tile V (divide by w)
        float OutRow2[4]{};       // world -> linear view Z from light (w)
        float OutTileOrigin[2]{}; // (col * 0.25, row * 0.5)
        bool Rendered = false;
    };
    inline std::atomic<bool> bWantPlayerShadowCaptures{ false };
    bool RenderPlayerShadowAtlas(IDirect3DDevice9* device, PlayerShadowTileRequest* tiles, uint32_t count,
        bool drawHeadProxy = false, const float headPos[3] = nullptr);
    IDirect3DTexture9* GetPlayerShadowAtlas();

    bool IsTemporalAntialiasing(int32_t value);
    Mode GetMode();

    // Render-thread decision for the entire scene, including the water and motion passes.
    inline bool NativeRayTracing = false;
    bool NeedsSceneResolve() { return GetMode() != Mode::Off || NativeRayTracing; }
    bool UsesRayTracingBridge()
    {
        const auto mode = GetMode();
        return NativeRayTracing || mode == Mode::DLAA || mode == Mode::FSR;
    }
    IDirect3DTexture9* GetMotionVectors();
    // [ANTIALIASING] ObjectDepthBias: how much nearer than the G-buffer's depth a pass drawing motion vectors over it
    // writes its own, so the depth test keeps it where its surface is what is seen
    float ObjectDepthBias();
    bool HistoryValid();
    bool IsSceneResolved();
    void OnFogDrawn();
    void OnPostFXDrawn();
}

// Bridge copies can outlive a D3D9 frame outside the device's own
// queue. A resize or idle eviction must not release an in-flight copy.
class TemporalTarget
{
public:
    enum class Usage { Local, Bridge };
    explicit TemporalTarget(Usage kind = Usage::Local) : usage(kind) {}

    bool Ensure(IDirect3DDevice9* device, UINT width, UINT height, D3DFORMAT format)
    {
        if (!device || !width || !height || rage::grcDevice::IsDeviceLost() || Upscaler::IsDxvkDeviceLost()) return false;
        if (!image.Matches(width, height, format) && (!CanRelease() || !image.Ensure(device, width, height, format)))
            return false;
        lastUsed = TemporalAA::SceneFrame;
        return true;
    }

    bool Current() const { return image && lastUsed == TemporalAA::SceneFrame; }
    IDirect3DTexture9* Texture() const { return image.texture; }
    IDirect3DSurface9* Surface() const { return image.surface; }

    bool RetireIfIdle()
    {
        return image && TemporalAA::SceneFrame - lastUsed >= 60 && CanRelease() && Release();
    }

    bool Release()
    {
        lastUsed = 0;
        return image.Release();
    }

private:
    bool CanRelease() const { return usage == Usage::Local || Upscaler::TargetCopiesComplete(image.texture); }

    PostFxPass::ColorTarget image;
    Usage usage;
    uint32_t lastUsed = 0;
};

// Render-thread histories are private to the local passes. Only publish
// a pair once both surfaces exist, and advance only after a successful draw.
class TemporalHistory
{
public:
    bool Ensure(IDirect3DDevice9* device, UINT width, UINT height, D3DFORMAT format)
    {
        if (!device || !width || !height || rage::grcDevice::IsDeviceLost() || Upscaler::IsDxvkDeviceLost()) return false;
        if (!targets[0].Matches(width, height, format))
        {
            if (PostFxPass::PassTargetCoolingDown(failedAt)) return false;
            Release();
            if (!targets[0].Create(device, width, height, format) || !targets[1].Create(device, width, height, format))
            {
                targets[0].Release();
                failedAt = PostFxPass::PassTargetFailureTime();
                return false;
            }
        }
        lastUsed = TemporalAA::SceneFrame;
        return true;
    }

    void Release()
    {
        for (auto& target : targets) target.Release();
        index = written = lastUsed = failedAt = 0;
    }

    void RetireIfIdle()
    {
        if (targets[0] && TemporalAA::SceneFrame - lastUsed >= 60) Release();
    }

    IDirect3DTexture9* Previous() const { return targets[index].texture; }
    IDirect3DSurface9* Next() const { return targets[index ^ 1u].surface; }
    void Commit()
    {
        index ^= 1u;
        written = TemporalAA::SceneFrame;
    }

    uint32_t written = 0;

private:
    PostFxPass::ColorTarget targets[2];
    uint32_t index = 0, lastUsed = 0;
    DWORD failedAt = 0;
};

class Temporal
{
public:
    // Settings from the ini
    static inline int32_t nJitterPhases = 8;
    static inline float fCurrentWeightMin = 0.08f;
    static inline float fCurrentWeightMax = 0.2f;
    static inline float fCurrentWeightPerPixel = 0.1f;
    static inline float fVarianceClipGamma = 1.25f;
    static inline float fLumaWeight = 1.0f;
    static inline float fObjectDepthBias = 0.00002f;
    static inline bool bObjectMotionVectors = true;
    static inline bool bMotionRepair = false;
    static inline bool bSkinnedMotionVectors = true;
    static inline float fCameraCutDistance = 25.0f;
    static inline int32_t nDLSSPreset = 0;
    static inline float fNeuralRenderingIntensity = 0.85f;
    static inline int32_t nNeuralRenderingStyle = 0;
    static inline float fNeuralRenderingLocalStructure = 1.15f;
    static inline float fNeuralRenderingLocalTone = 1.1f;
    static inline float fNeuralRenderingSkinStructure = 0.45f;
    static inline bool bNeuralRenderingAutoMask = true;
    static inline uint32_t nNeuralRenderingPasses = 1;
    static inline float fNeuralRenderingScale = 1.0f;
    static inline float fNeuralRenderingHaloGuard = 0.0f;
    static inline bool bNeuralRenderingInterleave = false;
    static inline float sharpnessByScale[3]{};
    static inline bool bReactiveMask = true;
    static inline float fReactiveScale = 2.0f;
    static inline float fReactiveMax = 0.75f;
    static inline bool bRainLayer = true;
    static inline bool bSteadyDepth = true;

    static inline HMODULE hm = NULL;

    // ---------------------------------------------------------------------------------------------
    // Resources, owned by PostFX device callbacks

    static inline TemporalHistory ColorHistory, DepthHistory;
    static inline TemporalTarget MotionRT{ TemporalTarget::Usage::Bridge };
    static inline TemporalTarget DepthRT{ TemporalTarget::Usage::Bridge };
    static inline TemporalTarget ReactiveRT{ TemporalTarget::Usage::Bridge };
    static inline TemporalTarget SceneCopy{ TemporalTarget::Usage::Bridge }; // rain and stipple filter
    static inline TemporalTarget BoneRT, OpaqueRT, RainLayer;
    static inline uint32_t OpaqueFrame = 0;                          // SceneFrame OpaqueRT was written in
    static inline UINT HistoryWidth = 0;
    static inline UINT HistoryHeight = 0;
    static inline bool bVertexTextureSupported = false;

    static constexpr int32_t BoneTexels = 144;        // 48 bones, 3 rows each
    static constexpr int32_t BoneFloats = BoneTexels * 4;
    static constexpr int32_t BoneRows = 512;          // distinct previous poses per frame

    static inline IDirect3DVertexShader9* VelocityRigidVS = nullptr;
    static inline IDirect3DVertexShader9* VelocityWheelVS = nullptr;
    static inline IDirect3DVertexShader9* VelocitySingleBoneVS = nullptr;
    static inline IDirect3DVertexShader9* VelocitySkinnedVS = nullptr;
    static inline IDirect3DPixelShader9* VelocityPS = nullptr;
    static inline IDirect3DPixelShader9* CameraMotionPS = nullptr;
    static inline IDirect3DPixelShader9* CameraMotionDepthPS = nullptr;
    static inline IDirect3DPixelShader9* ResolvePS = nullptr;
    static inline IDirect3DPixelShader9* ResolveInPlacePS = nullptr;
    static inline IDirect3DPixelShader9* OpaqueLumaPS = nullptr;
    static inline IDirect3DPixelShader9* ReactivePS = nullptr;
    static inline IDirect3DPixelShader9* RainLayerPS = nullptr;
    static inline IDirect3DPixelShader9* RainCompositePS = nullptr;
    static inline IDirect3DPixelShader9* SteadyDepthPS = nullptr;
    static inline IDirect3DVertexShader9* PlayerShadowRigidVS = nullptr;
    static inline IDirect3DVertexShader9* PlayerShadowSkinnedVS = nullptr;
    static inline IDirect3DPixelShader9* PlayerShadowPS = nullptr;
    static inline IDirect3DTexture9* PlayerShadowTex = nullptr;
    static inline IDirect3DSurface9* PlayerShadowDS = nullptr;

    static bool ObjectShadersLoaded()
    {
        return VelocityRigidVS && VelocitySkinnedVS && VelocityPS;
    }

    static void LoadShaders(IDirect3DDevice9* pDevice)
    {
        auto loadCompiledShader = [&](int resourceID, auto& shader) -> bool
        {
            if (shader)
                return true;
            HRSRC hRes = FindResourceW(hm, MAKEINTRESOURCEW(resourceID), RT_RCDATA);
            if (!hRes) return false;
            HGLOBAL hGlob = LoadResource(hm, hRes);
            if (!hGlob) return false;
            void* buffer = LockResource(hGlob);
            if (!buffer) return false;
            using ShaderType = std::remove_reference_t<decltype(shader)>;
            if constexpr (std::is_same_v<ShaderType, IDirect3DPixelShader9*>)
                return pDevice->CreatePixelShader((DWORD*)buffer, &shader) == S_OK && shader;
            else if constexpr (std::is_same_v<ShaderType, IDirect3DVertexShader9*>)
                return pDevice->CreateVertexShader((DWORD*)buffer, &shader) == S_OK && shader;
            return false;
        };

        loadCompiledShader(IDR_TEMPORAL_VS_RIGID, VelocityRigidVS);
        loadCompiledShader(IDR_TEMPORAL_VS_WHEEL, VelocityWheelVS);
        loadCompiledShader(IDR_TEMPORAL_VS_SINGLE_BONE, VelocitySingleBoneVS);
        loadCompiledShader(IDR_TEMPORAL_VS_SKINNED, VelocitySkinnedVS);
        loadCompiledShader(IDR_TEMPORAL_PS_VELOCITY, VelocityPS);
        loadCompiledShader(IDR_TEMPORAL_PS_CAMERA, CameraMotionPS);
        loadCompiledShader(IDR_TEMPORAL_PS_CAMERA_DEPTH, CameraMotionDepthPS);
        loadCompiledShader(IDR_TEMPORAL_PS_RESOLVE, ResolvePS);
        loadCompiledShader(IDR_TEMPORAL_PS_IN_PLACE, ResolveInPlacePS);
        loadCompiledShader(IDR_TEMPORAL_PS_OPAQUE_LUMA, OpaqueLumaPS);
        loadCompiledShader(IDR_TEMPORAL_PS_REACTIVE, ReactivePS);
        loadCompiledShader(IDR_TEMPORAL_PS_RAIN_LAYER, RainLayerPS);
        loadCompiledShader(IDR_TEMPORAL_PS_RAIN_COMPOSITE, RainCompositePS);
        loadCompiledShader(IDR_TEMPORAL_PS_STEADY_DEPTH, SteadyDepthPS);
        loadCompiledShader(IDR_TEMPORAL_VS_PLAYER_RIGID, PlayerShadowRigidVS);
        loadCompiledShader(IDR_TEMPORAL_VS_PLAYER_SKINNED, PlayerShadowSkinnedVS);
        loadCompiledShader(IDR_TEMPORAL_PS_PLAYER_SHADOW, PlayerShadowPS);

        IDirect3D9* d3d = nullptr;
        if (pDevice->GetDirect3D(&d3d) == S_OK && d3d)
        {
            D3DDEVICE_CREATION_PARAMETERS cp{};
            D3DDISPLAYMODE mode{};
            pDevice->GetCreationParameters(&cp);
            d3d->GetAdapterDisplayMode(cp.AdapterOrdinal, &mode);
            bVertexTextureSupported = SUCCEEDED(d3d->CheckDeviceFormat(cp.AdapterOrdinal, cp.DeviceType, mode.Format,
                D3DUSAGE_QUERY_VERTEXTEXTURE, D3DRTYPE_TEXTURE, D3DFMT_A32B32G32R32F));
            d3d->Release();
        }
    }

public:
    static void CreateResources(uint32_t width, uint32_t height)
    {
        HistoryWidth = width;
        HistoryHeight = height;
        ColorHistory.written = 0;
    }

    // Shared by the pre-reset hook and PostFX resource teardown.
    static void ReleaseSceneTargets()
    {
        SceneCopy.Release();
        RainLayer.Release();
        RainFrame = 0;
        StippleFrame = 0;
    }

    static void ReleaseResources(RenderScale::ResizeCopies* resizing = nullptr)
    {
        // A busy texture of the old size must not block Ensure on the first
        // frame of the new size. Only a live resize retains bridge inputs.
        if (resizing)
            resizing->KeepTemporal({ MotionRT.Texture(), DepthRT.Texture(), ReactiveRT.Texture(), SceneCopy.Texture() });
        MotionRT.Release();
        DepthRT.Release();
        ReactiveRT.Release();
        ReleaseSceneTargets();
        OpaqueRT.Release();
        ColorHistory.Release();
        DepthHistory.Release();
        ClearPlayerShadowCaptures();
        MotionFrame = 0;
        OpaqueFrame = 0;
        HistoryWidth = HistoryHeight = 0;
        ResolveFrame = 0;
        // A dynamic resize preserves the helper context, jitter sequence,
        // bone texture and player shadow atlas. None uses the render grid.
        if (resizing) return;
        BoneRT.Release();
        SAFE_RELEASE(BoneUpload);
        SAFE_RELEASE(PlayerShadowTex);
        SAFE_RELEASE(PlayerShadowDS);
        ResolvePresent = 0;
        UpscalerFrame = 0;
        UpscaleTried = 0;
        // Device reset can run on the main thread. Retire camera history
        // on the next render-thread scene.
        bSceneReset = true;
    }

    static bool MotionReady()
    {
        return MotionRT.Current() && DepthRT.Current() && CameraMotionPS;
    }

    // ---------------------------------------------------------------------------------------------
    // Jitter, main thread

    static inline std::atomic<uint32_t> ResolveFrame = 0;   // SceneFrame of the last resolve
    static inline std::atomic<uint32_t> PresentFrame = 1;   // every frame, a scene drawn or not; 0 is "never"
    static inline std::atomic<uint32_t> ResolvePresent = 0; // PresentFrame of the last resolve

    static bool IsJitterActive()
    {
        if (TemporalAA::GetMode() == TemporalAA::Mode::Off)
            return false;

        // Never jitter an image that is not resolved: e.g. post processing is off or failed to start. Counted in
        // frames, not scenes: frames without a scene would keep the last resolve recent forever.
        auto resolved = ResolvePresent.load();
        if (resolved == 0)
            return false;
        auto since = PresentFrame.load() - resolved;

        // Menus: only while the scene behind them is resolved every frame, as in the graphics settings, where without
        // the jitter DLSS and FSR had nothing to add and the scene stayed at the render size. A menu without the scene
        // stops the frame after the last resolve. Never on the map screen (3): the game still resolves a scene there,
        // and the map, drawn with the camera's projection, shook with FSR.
        if (CMenuManager::m_MenuActive && *CMenuManager::m_MenuActive)
            return since < 2 && !(pMenuTab && *pMenuTab == 3);
        return since < 10;
    }

    // CCamFinal sets up two camera viewports every frame: the game camera's and a second one (square, far clip 800)
    // that the scene is not rendered with. Only the one the G-buffer phase copies is jittered: a jittered viewport
    // that no resolve follows would show the jitter as it is.
    static inline std::array<rage::grcViewport*, 4> CameraViewports{};
    static inline rage::grcViewport* SceneViewport = nullptr;

    // The near plane is left out: the game moves it as the camera closes in on a wall, and the copy can hold the one
    // before, so those scenes went uncounted and every history (temporal AA's, the accumulations of SSR, SSGI and AO)
    // was dropped while walking along a wall. P[0][0] and P[1][1] hold the field of view and the aspect ratio, the
    // jitter only changes P[2][0] and P[2][1].
    static bool SameCamera(const rage::grcViewport* a, const rage::grcViewport* b)
    {
        return a->mWidth == b->mWidth && a->mHeight == b->mHeight && a->mFov == b->mFov &&
            a->mProjectionMatrix[0][0] == b->mProjectionMatrix[0][0] && a->mProjectionMatrix[1][1] == b->mProjectionMatrix[1][1];
    }

    // The G-buffer phase of the game viewport, not of the phone camera or of front end scenes: its viewport
    // is a copy of the camera viewport, which becomes the one that is jittered
    static bool IsCameraScene()
    {
        if (!CRenderPhase::sm_pCurrent || !*CRenderPhase::sm_pCurrent)
            return false;

        auto phaseViewport = reinterpret_cast<rage::grcViewport*>(*CRenderPhase::sm_pCurrent + 176);
        if (!phaseViewport->mIsPerspective)
            return false;

        if (!CameraViewports[0])
            return true;

        for (auto viewport : CameraViewports)
        {
            if (viewport && SameCamera(viewport, phaseViewport))
            {
                SceneViewport = viewport;
                return true;
            }
        }
        return false;
    }

    static inline injector::hook_back<void(__fastcall*)(void*, void*, rage::grcViewport*, float, float, float, float)> hbSetCameraPerspective;
    static void __fastcall SetCameraPerspective(void* _this, void* edx, rage::grcViewport* viewport, float fov, float aspect, float nearClip, float farClip)
    {
        if (viewport && std::find(CameraViewports.begin(), CameraViewports.end(), viewport) == CameraViewports.end())
        {
            std::rotate(CameraViewports.rbegin(), CameraViewports.rbegin() + 1, CameraViewports.rend());
            CameraViewports[0] = viewport;
        }

        if (!viewport || viewport != SceneViewport || !IsJitterActive() || viewport->mWidth <= 0 || viewport->mHeight <= 0)
            return hbSetCameraPerspective.fun(_this, edx, viewport, fov, aspect, nearClip, farClip);

        // NVIDIA recommends at least 16 phases for DLSS, 32 or more preferred
        auto phases = static_cast<uint32_t>(std::clamp(nJitterPhases, 2, 128));
        auto mode = TemporalAA::GetMode();
        if (mode == TemporalAA::Mode::DLAA)
            phases = std::max(phases, 32u);
        else if (mode == TemporalAA::Mode::FSR)
            phases = std::max(phases, 16u);
        if (RenderScale::IsActive())
        {
            const auto render = RenderScale::GetRenderWidth();
            const auto display = RenderScale::GetDisplayWidth();
            if (!render || !display)
                return hbSetCameraPerspective.fun(_this, edx, viewport, fov, aspect, nearClip, farClip);
            phases = std::max(phases, RenderScene::JitterPhaseCount(render, display));
        }
        // Both camera viewports must see the same phase. Advancing on
        // each Perspective call can skip half the horizontal Halton samples.
        const auto frame = CTimer::m_frameCount ? *CTimer::m_frameCount : PresentFrame.load();
        const auto [jitterX, jitterY] = RenderScene::TemporalJitter(frame, phases);

        // Perspective() copies these projection offsets into P[2][0] and P[2][1]. With P[2][3] = -1 the
        // rendered content moves by -offset in NDC, so this shifts the image right/down by jitterX/jitterY pixels,
        // pixels of the render size.
        auto shiftX = viewport->field_2D8;
        auto shiftY = viewport->field_2DC;
        auto width = static_cast<float>(RenderScale::ToRenderWidth(static_cast<uint32_t>(viewport->mWidth)));
        auto height = static_cast<float>(RenderScale::ToRenderHeight(static_cast<uint32_t>(viewport->mHeight)));
        if (!width || !height || !std::isfinite(shiftX) || !std::isfinite(shiftY))
            return hbSetCameraPerspective.fun(_this, edx, viewport, fov, aspect, nearClip, farClip);
        viewport->field_2D8 = shiftX - 2.0f * jitterX / width;
        viewport->field_2DC = shiftY + 2.0f * jitterY / height;
        hbSetCameraPerspective.fun(_this, edx, viewport, fov, aspect, nearClip, farClip);
        viewport->field_2D8 = shiftX;
        viewport->field_2DC = shiftY;
    }

    // ---------------------------------------------------------------------------------------------
    // Draw list markers

    class CTemporalDC : public CBaseDC
    {
    public:
        enum class Type : uint32_t
        {
            SceneBegin, SceneEnd, EntityBegin, VehicleBegin, PlayerVehicleBegin, EntityEnd
        };

        Type type;
        void* entity;

    public:
        CTemporalDC(Type t, void* e = nullptr) : CBaseDC()
        {
            type = t;
            entity = e;
        }

        void DrawCommand() override
        {
            switch (type)
            {
            case Type::SceneBegin: OnSceneBegin(); break;
            case Type::SceneEnd: OnSceneEnd(); break;
            case Type::EntityBegin:
            case Type::VehicleBegin:
            case Type::PlayerVehicleBegin: OnEntityBegin(entity, type); break;
            case Type::EntityEnd: OnEntityEnd(entity); break;
            }
        }

        int32_t GetSize() override
        {
            return sizeof(CTemporalDC);
        }
    };

    static inline bool bBuildingSceneList = false;
    // Identify the car on the list builder. The render thread only receives
    // the marker, even when the player leaves the car before replay.
    struct BodyMotion
    {
        UINT primitives;
        bool skinned;
        float centre[3], previous[3];
    };
    static inline BodyMotion playerBody{};
    static inline BodyMotion playerPed{};
    static inline void* PlayerPedEntity = nullptr;
    static inline std::atomic<bool> markPlayerVehicle = false;
    static inline uintptr_t BuildingPlayerCar = 0;

    static void Append(CTemporalDC::Type type, void* entity = nullptr)
    {
        auto dc = new CTemporalDC(type, entity);
        if (dc)
            dc->Append();
    }

    template<size_t N>
    struct AddToDrawListHook
    {
        static inline SafetyHookInline hook{};
        static int __fastcall AddToDrawList(void* entity, void* edx, int a2, int a3, int a4, int a5)
        {
            const auto around = bBuildingSceneList ? CRenderPhaseDeferredLighting_SceneToGBuffer::AroundEntity : nullptr;
            if (around)
                around(entity, true);
            int result;
            if (!bBuildingSceneList || (!bObjectMotionVectors && !TemporalAA::bWantPlayerShadowCaptures.load(std::memory_order_relaxed)))
                result = hook.unsafe_thiscall<int>(entity, a2, a3, a4, a5);
            else
            {
                auto marker = CTemporalDC::Type::EntityBegin;
                if constexpr (N == 1)
                    marker = BuildingPlayerCar && BuildingPlayerCar == reinterpret_cast<uintptr_t>(entity) ?
                        CTemporalDC::Type::PlayerVehicleBegin : CTemporalDC::Type::VehicleBegin;
                Append(marker, entity);
                result = hook.unsafe_thiscall<int>(entity, a2, a3, a4, a5);
                Append(CTemporalDC::Type::EntityEnd, entity);
            }
            if (around)
                around(entity, false);
            return result;
        }
    };

    // ---------------------------------------------------------------------------------------------
    // Render thread: scene camera

    static inline float sceneIntervalMs = 16.6f;
    static inline std::atomic<bool> bSceneReset = false;

    // Scene numbers remain consecutive across a pause without any camera
    // draws. Timestamp the same point in every scene, including local TAA.
    static bool AdvanceSceneClock()
    {
        static int64_t previous = 0;
        const auto now = Win32FrameClock::Now().QuadPart;
        const double elapsed = RenderScene::FrameIntervalMs(previous, now, Win32FrameClock::Frequency());
        previous = now;
        sceneIntervalMs = elapsed ? std::clamp(float(elapsed), 1.0f, 200.0f) : 16.6f;
        return elapsed > 0.0;
    }

    static void OnSceneBegin()
    {
        using namespace TemporalAA;

        FrameGeneration::BeginScene();
        RenderScale::BeginScene();
        const bool continuous = AdvanceSceneClock();

        // A missing camera still separates two scenes. Never reuse a pose from before the gap.
        PreviousCamera = CurrentCamera;
        auto& camera = CurrentCamera;
        camera = {};
        camera.Frame = ++SceneFrame;
        auto viewport = rage::GetCurrentViewport();
        if (!viewport)
        {
            NativeRayTracing = false;
            if (PublishedRT) ClearRayTracing();
            BeginCapture();
            return;
        }

        camera.View = TemporalMath::Matrix::From(viewport->mViewMatrix);
        camera.Projection = TemporalMath::Matrix::From(viewport->mProjectionMatrix);
        camera.ProjectionNoJitter = camera.Projection;
        SceneViewportWidth = viewport->mWidth;
        SceneViewportHeight = viewport->mHeight;
        // The size the scene renders at
        camera.Width = static_cast<int32_t>(RenderScale::ToRenderWidth(static_cast<uint32_t>(viewport->mWidth)));
        camera.Height = static_cast<int32_t>(RenderScale::ToRenderHeight(static_cast<uint32_t>(viewport->mHeight)));
        camera.Near = viewport->mNearClip;
        camera.Far = viewport->mFarClip;
        camera.LogDepthRange = RenderScene::ComputeLogDepthRange(camera.Near, camera.Far);
        camera.FovY = viewport->mFov * 0.017453292f;
        const double verticalScale = std::abs(camera.Projection.m[1][1]);
        if (!(camera.FovY > 0.0f && camera.FovY < 3.14159265f) && verticalScale > 1e-8)
            camera.FovY = static_cast<float>(2.0 * std::atan(1.0 / verticalScale));

        if (viewport->mIsPerspective)
        {
            camera.JitterNdc[0] = viewport->mProjectionMatrix[2][0] - viewport->field_2D8;
            camera.JitterNdc[1] = viewport->mProjectionMatrix[2][1] - viewport->field_2DC;
            camera.ProjectionNoJitter.m[2][0] = viewport->field_2D8;
            camera.ProjectionNoJitter.m[2][1] = viewport->field_2DC;
        }

        camera.JitterPixels[0] = -camera.JitterNdc[0] * 0.5f * static_cast<float>(camera.Width);
        camera.JitterPixels[1] = camera.JitterNdc[1] * 0.5f * static_cast<float>(camera.Height);
        camera.ViewProjectionNoJitter = camera.View * camera.ProjectionNoJitter;
        camera.Valid = viewport->mIsPerspective && camera.Width > 0 && camera.Height > 0 &&
            camera.LogDepthRange > 0.0f && std::isfinite(camera.LogDepthRange) && std::isfinite(1.0f / camera.Near) &&
            camera.FovY > 0.0f && camera.FovY < 3.14159265f &&
            std::isfinite(camera.JitterPixels[0]) && std::isfinite(camera.JitterPixels[1]) &&
            std::abs(camera.Projection.m[0][0]) > 1e-8 && verticalScale > 1e-8 &&
            camera.Projection.FitsShader() && camera.ViewProjectionNoJitter.FitsShader() &&
            camera.View.TryInverse(camera.InverseView) && camera.Basis.FromRows(camera.InverseView.m);
        camera.Cut = camera.Valid && (!continuous || IsCameraCut());

        Upscaler::Update();
        RetireSceneTargets();
        const auto mode = GetMode();
        const bool local = mode == Mode::Off || mode == Mode::TAA;
        NativeRayTracing = camera.Valid && local && !RenderScale::IsActive() && Upscaler::RayTracingAvailableAndRequested();
        // Preserve the configuration through menus, loading and a pending
        // render-scale reset. Only retire it for a deliberate local mode.
        if (camera.Valid && (!local || !RenderScale::IsActive()) &&
            !(CMenuManager::m_MenuActive && *CMenuManager::m_MenuActive))
        {
            FrameGeneration::SetLocalPresentation(local);
            if (local && !NativeRayTracing) Upscaler::ReleaseConfiguration();
        }
        if ((!camera.Valid || (local && !NativeRayTracing)) && PublishedRT)
            ClearRayTracing();
        if (camera.Valid && (mode != Mode::Off || NativeRayTracing) && CameraMotionPS)
        {
            auto device = RealDevice();
            if (MotionRT.Ensure(device, HistoryWidth, HistoryHeight, D3DFMT_G16R16F))
                DepthRT.Ensure(device, HistoryWidth, HistoryHeight, D3DFMT_R32F);
        }
        BeginCapture();
    }

    // ---------------------------------------------------------------------------------------------
    // Render thread: moving entities

    struct DeclInfo
    {
        uint32_t Streams = 0;
        uint16_t PositionStream = 0, PositionOffset = 0;
        uint8_t PositionType = D3DDECLTYPE_UNUSED;
        bool Skinned = false;
        bool HasWeights = false;
    };

    struct DrawRecord
    {
        IDirect3DIndexBuffer9* IndexBuffer = nullptr;
        IDirect3DVertexBuffer9* VertexBuffer = nullptr;
        GtaIV::MotionStream Stream{};
        UINT StartIndex = 0;
        UINT PrimitiveCount = 0;
        UINT NumVertices = 0;
        float World[16]{};
        int32_t Bones = -1;            // offset in the bone pool of the same frame
        int32_t Wheel = -1;
    };

    struct EntityRecord
    {
        std::vector<DrawRecord> Draws;
        GtaIV::MotionDrawCounts Counts;

        void Append(const DrawRecord& draw)
        {
            Draws.push_back(draw);
            Counts.Add(draw.PrimitiveCount);
        }

        void Clear()
        {
            Draws.clear();
            Counts = {};
        }
    };

    static constexpr uint32_t MaxStreams = 4;

    // Captures retain every buffer for the replay. Bindings borrow those
    // references only until the batch ends or a user-memory draw intervenes.
    struct ReplayBindings
    {
        struct Stream
        {
            IDirect3DVertexBuffer9* buffer;
            UINT offset, stride;
            bool operator==(const Stream&) const = default;
        };
        RenderScene::DrawBinding<Stream> streams[MaxStreams];
        RenderScene::DrawBinding<IDirect3DVertexDeclaration9*> declaration;
        RenderScene::DrawBinding<IDirect3DIndexBuffer9*> indices;
        RenderScene::DrawBinding<IDirect3DVertexShader9*> shader;

        bool BindShader(IDirect3DDevice9* device, IDirect3DVertexShader9* next)
        {
            return next && shader.Set(next, [device](auto* vs) { return SUCCEEDED(device->SetVertexShader(vs)); });
        }
    };

    struct Capture
    {
        IDirect3DVertexDeclaration9* Decl = nullptr;
        IDirect3DVertexBuffer9* Streams[MaxStreams]{};
        UINT Offsets[MaxStreams]{};
        UINT Strides[MaxStreams]{};
        uint32_t StreamCount = 0;
        IDirect3DIndexBuffer9* Indices = nullptr;
        D3DPRIMITIVETYPE Type = D3DPT_TRIANGLELIST;
        INT BaseVertex = 0;
        UINT MinIndex = 0;
        UINT NumVertices = 0;
        UINT StartIndex = 0;
        UINT PrimitiveCount = 0;
        DWORD CullMode = D3DCULL_CCW;
        float World[16]{};
        float PrevWorld[16]{};
        float WorldViewProj[16]{};
        bool Skinned = false;
        bool SingleBone = false;
        bool PlayerTire = false;
        bool SkinnedTire = false;
        bool RigidRim = false;
        bool AdjustedTirePalette = false;
        int32_t Bones = -1;             // current bones, offset in the current bone pool
        int32_t PrevBones = -1;         // previous bones, offset in the previous bone pool
        int32_t BoneRow = -1;
        int32_t Wheel = -1, PrevWheel = -1;

        bool BindGeometry(IDirect3DDevice9* device, ReplayBindings& bound) const
        {
            if (!bound.declaration.Set(Decl, [device](auto* decl) {
                return SUCCEEDED(device->SetVertexDeclaration(decl));
            })) return false;
            for (uint32_t i = 0; i < StreamCount; ++i)
                if (!bound.streams[i].Set({Streams[i], Offsets[i], Strides[i]}, [device,i](const auto& stream) {
                    return SUCCEEDED(device->SetStreamSource(i,stream.buffer,stream.offset,stream.stride));
                })) return false;
            return bound.indices.Set(Indices, [device](auto* buffer) { return SUCCEEDED(device->SetIndices(buffer)); });
        }

        bool Draw(IDirect3DDevice9* device) const
        {
            return SUCCEEDED(device->DrawIndexedPrimitive(Type, BaseVertex, MinIndex, NumVertices, StartIndex, PrimitiveCount));
        }

        void RetainBuffers() const
        {
            Decl->AddRef();
            Indices->AddRef();
            for (auto* stream : Streams)
                if (stream) stream->AddRef();
        }

        void ReleaseBuffers()
        {
            SAFE_RELEASE(Decl);
            SAFE_RELEASE(Indices);
            for (auto& stream : Streams)
                SAFE_RELEASE(stream);
        }
    };

    // Keep each declaration alive while its address identifies a layout.
    // Reuse storage across captures, never a pointer from an unloaded mesh.
    static inline std::vector<std::pair<IDirect3DVertexDeclaration9*, DeclInfo>> DeclCache;
    static inline std::unordered_map<void*, EntityRecord> EntitiesCurrent;
    static inline std::unordered_map<void*, EntityRecord> EntitiesPrevious;
    static inline std::vector<float> BonesCurrent;
    static inline std::vector<float> BonesPrevious;
    static inline GtaIV::MotionPoseComparison PoseComparison;
    static inline std::vector<GtaIV::WheelPose> WheelsCurrent, WheelsPrevious;

    // Count successful draws, including submeshes that reuse an upload.
    struct TireMotionStats
    {
        unsigned frames, rigid, skinned, unmatched, replayed, stabilized, layoutOverrides, hubMatches;
        struct PlayerDraws
        {
            unsigned captured, unmatched, moving, replayed, adjusted;
        };
        PlayerDraws playerRigid, playerSkinned;
        unsigned playerScenes, playerTirePalettes;
        bool playerSeen;
        bool tracing;

        void Begin()
        {
            const bool enabled = FrameGeneration::TraceObjectMotion();
            markPlayerVehicle.store(enabled || FrameGeneration::IsEnabled(),std::memory_order_relaxed);
            if (!enabled)
            {
                if (tracing) *this = {};
                return;
            }
            if (frames == 300)
            {
                FusionLog::Write("FrameGeneration", "Motion",
                    "Tyre draws over %u scenes, rigid %u, skinned %u, rigid unmatched %u, replayed %u, spin stabilized %u, tyre/rim layout overrides %u, hub matches across meshes %u",
                    frames, rigid, skinned, unmatched, replayed, stabilized, layoutOverrides, hubMatches);
                FusionLog::Write("FrameGeneration", "Motion",
                    "Player vehicle in %u scenes, tyre draws captured/unmatched/moving/replayed, rigid %u/%u/%u/%u (spin stabilized %u), skinned %u/%u/%u/%u (previous palette %u, adjusted palette %u)",
                    playerScenes, playerRigid.captured, playerRigid.unmatched, playerRigid.moving, playerRigid.replayed, playerRigid.adjusted,
                    playerSkinned.captured, playerSkinned.unmatched, playerSkinned.moving, playerSkinned.replayed, playerSkinned.adjusted, playerTirePalettes);
                *this = {};
            }
            playerSeen = false;
            tracing = true;
            ++frames;
        }
    };
    static inline TireMotionStats TireStats{};

    // Track the state touched by replay while recording each draw. Motion
    // and player shadows have separate lifetimes and can use different poses.
    struct CaptureBatch
    {
        std::vector<Capture> draws;
        UINT streams;
        bool skinned, previousPose, wheels = false;
        bool rigidRims = false;
        bool tirePalettes = false;

        CaptureBatch() : streams(0), skinned(false), previousPose(false) {}

        void Append(const Capture& capture)
        {
            draws.push_back(capture);
            streams = (std::max)(streams, capture.StreamCount);
            skinned |= capture.Skinned;
            wheels |= capture.Wheel >= 0;
            rigidRims |= capture.RigidRim;
            tirePalettes |= capture.SkinnedTire && capture.PrevBones >= 0;
            previousPose |= capture.PrevBones >= 0;
        }

        void Clear()
        {
            for (auto& capture : draws) capture.ReleaseBuffers();
            draws.clear();
            streams = 0;
            skinned = previousPose = wheels = rigidRims = tirePalettes = false;
        }
    };
    static inline CaptureBatch Captures;
    static inline CaptureBatch PlayerShadowCaptures;
    static inline uint32_t PlayerShadowFrame = 0;
    static inline void* PlayerShadowEntity = nullptr;
    static inline bool bCapturingPlayerShadow = false;
    struct EntityScope
    {
        void* entity;
        bool vehicle;
        bool playerVehicle;
        EntityRecord* current = nullptr;
        const EntityRecord* previous = nullptr;

        void ResolveMotion()
        {
            if (current) return;
            // Nested entities can rehash the current map. References to its
            // records stay valid until capture ends, unlike map iterators.
            current = &EntitiesCurrent[entity];
            if (!bReprojectObjects) return;
            const auto prior = EntitiesPrevious.find(entity);
            if (prior != EntitiesPrevious.end()) previous = &prior->second;
        }
    };
    static inline std::vector<EntityScope> EntityStack;
    static inline IDirect3DSurface9* SceneDepthSurface = nullptr;
    static inline bool bCapturing = false;
    static inline bool bReprojectObjects = false;
    static inline uint32_t ObjectCaptureFrame = 0;
    static inline DWORD RenderThreadId = 0;
    static inline thread_local bool bInternalDraw = false;

    static void ClearPlayerShadowCaptures()
    {
        PlayerShadowCaptures.Clear();
        PlayerShadowFrame = 0;
    }

    static void BeginCapture()
    {
        EndCaptureCleanup();
        ClearPlayerShadowCaptures();
        PartialMotion = false;
        TireStats.Begin();
        playerBody = {};
        playerPed = {};
        const bool reset = bSceneReset.exchange(false);
        if (reset)
        {
            TemporalAA::CurrentCamera.Cut = TemporalAA::CurrentCamera.Valid;
            sceneIntervalMs = 16.6f;
        }
        const auto& camera = TemporalAA::CurrentCamera;
        TemporalAA::CameraHistory.Advance(camera.Frame, camera.Valid, camera.Cut);
        // An interrupted G-buffer pass never swapped its draws and pose
        // pools. Start both sides afresh in that case or after device loss.
        if (reset || bCapturing || bCapturingPlayerShadow)
        {
            ObjectCaptureFrame = 0;
            EntitiesCurrent.clear();
            EntitiesPrevious.clear();
            BonesCurrent.clear();
            BonesPrevious.clear();
            WheelsCurrent.clear();
            WheelsPrevious.clear();
        }

        bCapturing = TemporalAA::NeedsSceneResolve() && TemporalAA::CurrentCamera.Valid && MotionReady() && bObjectMotionVectors && ObjectShadersLoaded();
        // A missing scene-end marker can leave an older pose pool in place.
        // Reject it before matching wheels and bones, even on a continuous
        // camera path. Still collect this frame as the next reference.
        bReprojectObjects = bCapturing && TemporalAA::CanReproject(ObjectCaptureFrame);
        bCapturingPlayerShadow = TemporalAA::bWantPlayerShadowCaptures.load(std::memory_order_relaxed);
        PlayerPedEntity = (bCapturing && CPlayer::getLocalPlayerPed)
            ? reinterpret_cast<void*>(CPlayer::getLocalPlayerPed()) : nullptr;
        PlayerShadowEntity = (bCapturingPlayerShadow && CPlayer::getLocalPlayerPed)
            ? reinterpret_cast<void*>(CPlayer::getLocalPlayerPed()) : nullptr;
        if (!PlayerShadowEntity)
            bCapturingPlayerShadow = false;
        RenderThreadId = GetCurrentThreadId();
        if (bCapturing || bCapturingPlayerShadow)
            InstallDrawHook();
    }

    static void EndCaptureCleanup()
    {
        Captures.Clear();
        for (auto& entry : DeclCache) entry.first->Release();
        DeclCache.clear();
        PoseComparison = {};
        EntityStack.clear();
        SAFE_RELEASE(SceneDepthSurface);
    }

    static void OnEntityBegin(void* entity, CTemporalDC::Type marker)
    {
        if (bCapturing || bCapturingPlayerShadow)
        {
            const bool vehicle = marker != CTemporalDC::Type::EntityBegin;
            const bool playerVehicle = marker == CTemporalDC::Type::PlayerVehicleBegin;
            if (playerVehicle && TireStats.tracing && !TireStats.playerSeen)
            {
                ++TireStats.playerScenes;
                TireStats.playerSeen = true;
            }
            const auto* parent = EntityStack.empty() ? nullptr : &EntityStack.back();
            EntityStack.push_back({entity, vehicle || (parent && parent->vehicle),
                playerVehicle || (!vehicle && parent && parent->playerVehicle)});
        }
    }

    static void OnEntityEnd(void* entity)
    {
        if ((bCapturing || bCapturingPlayerShadow) && !EntityStack.empty())
            EntityStack.pop_back();
    }

    static DeclInfo GetDeclInfo(IDirect3DVertexDeclaration9* decl)
    {
        // Most neighbouring submeshes share a layout. Check the last hit first.
        for (auto& entry : DeclCache)
        {
            if (entry.first != decl) continue;
            if (&entry != &DeclCache.front()) std::swap(entry, DeclCache.front());
            return DeclCache.front().second;
        }

        DeclInfo info;
        D3DVERTEXELEMENT9 elements[MAXD3DDECLLENGTH + 1]{};
        UINT count = MAXD3DDECLLENGTH + 1;
        if (decl && decl->GetDeclaration(elements, &count) == S_OK && count <= MAXD3DDECLLENGTH + 1)
        {
            for (UINT i = 0; i < count && elements[i].Stream != 0xFF; ++i)
            {
                info.Streams = std::max<uint32_t>(info.Streams, elements[i].Stream + 1u);
                if (elements[i].Usage == D3DDECLUSAGE_POSITION && elements[i].UsageIndex == 0)
                {
                    info.PositionStream = elements[i].Stream;
                    info.PositionOffset = elements[i].Offset;
                    info.PositionType = elements[i].Type;
                }
                if (elements[i].Usage == D3DDECLUSAGE_BLENDINDICES && elements[i].UsageIndex == 0)
                    info.Skinned = true;
                if (elements[i].Usage == D3DDECLUSAGE_BLENDWEIGHT && elements[i].UsageIndex == 0)
                    info.HasWeights = true;
            }
            DeclCache.emplace_back(decl, info);
            decl->AddRef();
            return info;
        }
        // A transient query failure invalidates this capture only.
        return {};
    }

    // Where a draw stands, to tell draws of one mesh apart: skinned, its first bone's offset from the entity (a car's
    // draws hold only the car's position, each wheel's own place is in its bone), which the car's speed does not move;
    // otherwise its world matrix's position (rows or columns, whichever holds it)
    static void DrawPosition(const float* world, const float* bones, float out[3])
    {
        const bool rows = std::abs(world[12]) + std::abs(world[13]) + std::abs(world[14]) >= std::abs(world[3]) + std::abs(world[7]) + std::abs(world[11]);
        for (int k = 0; k < 3; ++k)
            out[k] = bones ? bones[k * 4 + 3] : rows ? world[12 + k] : world[k * 4 + 3];
    }

    static const float* PreviousBones(const DrawRecord& d)
    {
        return d.Bones >= 0 && static_cast<size_t>(d.Bones + BoneFloats) <= BonesPrevious.size() ? &BonesPrevious[d.Bones] : nullptr;
    }

    // The same draw in the previous frame: the same mesh, and of those, a car's four wheels drawing one, the one that
    // stood nearest (the same place in the entity's list first, as a tie). By the list's place alone, a draw more or
    // fewer before them (lights, damage, a LOD) took another wheel's matrix, and the wheel smeared towards it.
    static const DrawRecord* FindPrevious(const EntityRecord& entity, size_t ordinal, const DrawRecord& current)
    {
        const auto& draws = entity.Draws;
        auto matches = [&](const DrawRecord& d)
        {
            return d.PrimitiveCount == current.PrimitiveCount &&
                d.IndexBuffer == current.IndexBuffer && d.VertexBuffer == current.VertexBuffer &&
                d.Stream == current.Stream && d.StartIndex == current.StartIndex &&
                d.NumVertices == current.NumVertices &&
                (d.Bones >= 0) == (current.Bones >= 0) && (d.Wheel >= 0) == (current.Wheel >= 0);
        };

        if (draws.size() == 1 && current.Wheel < 0)
            return matches(draws.front()) ? &draws.front() : nullptr;
        if (!entity.Counts.Possible(current.PrimitiveCount)) return nullptr;
        // Resolve identity before fetching either pose. A reordered part
        // can still be unique and a count collision may have no match.
        auto next = draws.begin();
        const DrawRecord* best;
        if (ordinal < draws.size() && matches(draws[ordinal]))
            best = &draws[ordinal];
        else
        {
            next = std::find_if(next, draws.end(), matches);
            if (next == draws.end()) return nullptr;
            best = &*next;
            ++next;
        }
        const bool competing = next != draws.end() && entity.Counts.MayRepeat(current.PrimitiveCount);
        if (!competing && current.Wheel < 0) return best;

        float position[3];
        const float* bones = current.Bones >= 0 && static_cast<size_t>(current.Bones + BoneFloats) <= BonesCurrent.size() ? &BonesCurrent[current.Bones] : nullptr;
        if (current.Wheel >= 0) std::copy_n(WheelsCurrent[current.Wheel].Center(), 3, position);
        else DrawPosition(current.World, bones, position);
        auto distance = [&](const DrawRecord& d)
        {
            float p[3];
            if (d.Wheel >= 0) std::copy_n(WheelsPrevious[d.Wheel].Center(), 3, p);
            else DrawPosition(d.World, PreviousBones(d), p);
            return (p[0] - position[0]) * (p[0] - position[0]) + (p[1] - position[1]) * (p[1] - position[1]) + (p[2] - position[2]) * (p[2] - position[2]);
        };

        float bestDistance = distance(*best);
        if (!competing || bestDistance == 0.0f) next = draws.end();
        for (; next != draws.end(); ++next)
        {
            const auto& d = *next;
            if (&d == best || !matches(d))
                continue;
            const float dd = distance(d);
            if (dd < bestDistance)
            {
                best = &d;
                bestDistance = dd;
                if (dd == 0.0f) break;
            }
        }
        if (current.Wheel >= 0 && !GtaIV::WheelPose::CanTrack(bestDistance))
            return nullptr;
        return best;
    }

    // The original WVP, jitter and tyre deformation are in the pose.
    // No buffer from the previous LOD is read. Reject ambiguous poses.
    static const DrawRecord* FindPreviousHub(const EntityRecord& entity, const GtaIV::WheelPose& current)
    {
        const DrawRecord* match = nullptr;
        for (const auto& draw : entity.Draws)
        {
            if (draw.Wheel < 0 || !current.CompatibleHub(WheelsPrevious[draw.Wheel])) continue;
            if (match && !WheelsPrevious[match->Wheel].SameUpload(WheelsPrevious[draw.Wheel])) return nullptr;
            match = &draw;
        }
        return match;
    }

    // Consecutive submeshes often use the same palette. Store it once,
    // keeping offsets stable even when the pool grows.
    static bool ReadBonePalette(IDirect3DDevice9* device, int32_t& offset)
    {
        float palette[BoneFloats];
        if (FAILED(device->GetVertexShaderConstantF(64, palette, BoneTexels)))
            return false;
        const size_t size = BonesCurrent.size();
        if (size >= BoneFloats && !std::memcmp(&BonesCurrent[size - BoneFloats], palette, sizeof(palette)))
            offset = static_cast<int32_t>(size - BoneFloats);
        else
        {
            offset = static_cast<int32_t>(size);
            BonesCurrent.insert(BonesCurrent.end(), palette, palette + BoneFloats);
        }
        return true;
    }

    // Rigid tyres use their own transform before WVP. Resolve the path
    // before reading c64, which doubles as the start of the bone palette.
    enum class WheelRead { Ready, Hidden, Failed };
    static WheelRead ReadWheel(IDirect3DDevice9* device, DrawRecord& draw, const DeclInfo& layout,
        GtaIV::MotionPath& path, bool& skinnedTire, bool& rim)
    {
        IDirect3DVertexShader9* shader = nullptr;
        if (FAILED(device->GetVertexShader(&shader)) || !shader)
            return WheelRead::Failed;
        const auto id = DrawCapture::ShaderNumber(shader, false);
        shader->Release();
        if (!id) return WheelRead::Failed;
        path = GtaIV::VehicleMotionPath(id, layout.Skinned, layout.HasWeights);
        if (path == GtaIV::MotionPath::MissingIndices) return WheelRead::Failed;
        skinnedTire = GtaIV::SkinnedTireShader(id);
        rim = GtaIV::RimShader(id);
        if (TireStats.tracing)
        {
            TireStats.skinned += skinnedTire;
            TireStats.layoutOverrides += layout.Skinned &&
                path != GtaIV::VehicleMotionPath(0, layout.Skinned, layout.HasWeights);
        }
        if (path != GtaIV::MotionPath::Tire) return WheelRead::Ready;

        BOOL deform = FALSE;
        GtaIV::WheelPose pose;
        if (!VelocityWheelVS || (id == 2762 && FAILED(device->GetVertexShaderConstantB(9, &deform, 1))) ||
            FAILED(device->GetVertexShaderConstantF(64, pose.data, deform ? 6 : 4)) ||
            FAILED(device->GetVertexShaderConstantF(8, pose.data + 24, 4))) return WheelRead::Failed;
        const auto& jitter = TemporalAA::CurrentCamera.JitterNdc;
        pose.FinishCapture(jitter[0], jitter[1], deform != FALSE);
        if (!pose.Valid()) return pose.CollapsedToPoint() ? WheelRead::Hidden : WheelRead::Failed;
        if (WheelsCurrent.empty() || !pose.SameUpload(WheelsCurrent.back()))
            WheelsCurrent.push_back(pose);
        draw.Wheel = static_cast<int32_t>(WheelsCurrent.size() - 1);
        return WheelRead::Ready;
    }

    static void CaptureDraw(IDirect3DDevice9* device, D3DPRIMITIVETYPE type, INT baseVertex, UINT minIndex, UINT numVertices, UINT startIndex, UINT primitiveCount)
    {
        if (type != D3DPT_TRIANGLELIST && type != D3DPT_TRIANGLESTRIP)
            return;

        auto& scope = EntityStack.back();
        const bool shadow = bCapturingPlayerShadow && scope.entity == PlayerShadowEntity && PlayerShadowCaptures.draws.size() < 48;
        if (!bCapturing && !shadow) return;

        // What every draw is recorded with: most entities stand still, and the rest of the state is taken only for
        // the draws that moved
        IDirect3DVertexDeclaration9* decl = nullptr;
        IDirect3DIndexBuffer9* indices = nullptr;
        if (device->GetVertexDeclaration(&decl) != S_OK || !decl ||
            FAILED(device->GetIndices(&indices)) || !indices)
        {
            if (bCapturing) PartialMotion = true;
            SAFE_RELEASE(decl);
            SAFE_RELEASE(indices);
            return;
        }
        IDirect3DVertexBuffer9* positionBuffer = nullptr;
        UINT positionOffset = 0, positionStride = 0;
        const auto declInfo = GetDeclInfo(decl);
        const UINT slot = declInfo.PositionStream;
        DrawRecord draw;
        const bool readable = declInfo.Streams && declInfo.Streams <= MaxStreams && declInfo.PositionType != D3DDECLTYPE_UNUSED &&
            SUCCEEDED(device->GetStreamSource(slot, &positionBuffer, &positionOffset, &positionStride)) && positionBuffer &&
            SUCCEEDED(device->GetVertexShaderConstantF(0, draw.World, 4));
        auto path = declInfo.Skinned ? GtaIV::MotionPath::Weighted : GtaIV::MotionPath::Rigid;
        bool skinnedTire = false, rim = false;
        const auto wheel = readable && bCapturing && scope.vehicle ?
            ReadWheel(device, draw, declInfo, path, skinnedTire, rim) : WheelRead::Ready;
        const bool skinned = path == GtaIV::MotionPath::Weighted || path == GtaIV::MotionPath::SingleBone;
        if (!readable || wheel != WheelRead::Ready || (skinned && !ReadBonePalette(device, draw.Bones)))
        {
            // A fully collapsed wheel contributes no pixels. Dropping it
            // must not disable moving-shadow tracking for the entire frame.
            if (bCapturing && wheel != WheelRead::Hidden) PartialMotion = true;
            decl->Release();
            indices->Release();
            SAFE_RELEASE(positionBuffer);
            return;
        }

        // Shadow-only captures share the current pose pool even with TAA off.
        // OnSceneEnd moves it to BonesPrevious before deferred lighting.
        const DrawRecord* previous = nullptr;
        if (bCapturing)
        {
            draw.IndexBuffer = indices;
            draw.VertexBuffer = positionBuffer;
            draw.Stream = GtaIV::MotionStream::From(positionOffset, positionStride, baseVertex,
                declInfo.PositionOffset, static_cast<uint8_t>(type), declInfo.PositionType,
                path == GtaIV::MotionPath::SingleBone);
            draw.StartIndex = startIndex;
            draw.PrimitiveCount = primitiveCount;
            draw.NumVertices = numVertices;
            scope.ResolveMotion();
            if (scope.previous)
            {
                previous = FindPrevious(*scope.previous, scope.current->Draws.size(), draw);
                if (!previous && draw.Wheel >= 0)
                {
                    previous = FindPreviousHub(*scope.previous, WheelsCurrent[draw.Wheel]);
                    if (previous && TireStats.tracing) ++TireStats.hubMatches;
                }
            }
            if (draw.Wheel >= 0 && TireStats.tracing)
            {
                ++TireStats.rigid;
                TireStats.unmatched += !previous;
            }
            scope.current->Append(draw);
        }

        const bool worldMoved = previous && std::memcmp(previous->World, draw.World, sizeof(draw.World)) != 0;
        const float* prior = previous && skinned ? PreviousBones(*previous) : nullptr;
        // Use the largest matched body draw. Wheel hubs move independently
        // of the chassis, and their spin must never move its shadow.
        if (scope.playerVehicle && bReprojectObjects && previous && !skinnedTire && !rim &&
            draw.Wheel < 0 && previous->Wheel < 0 && (skinned ? prior != nullptr : previous->Bones < 0) &&
            (skinned != playerBody.skinned ? skinned : primitiveCount > playerBody.primitives))
        {
            GtaIV::ChassisOrigin(draw.World,skinned ? &BonesCurrent[draw.Bones] : nullptr,playerBody.centre);
            GtaIV::ChassisOrigin(previous->World,prior,playerBody.previous);
            playerBody.primitives = primitiveCount;
            playerBody.skinned = skinned;
        }
        else if (PlayerPedEntity && scope.entity == PlayerPedEntity && !scope.vehicle &&
            bReprojectObjects && previous && (skinned ? prior != nullptr : previous->Bones < 0) &&
            (skinned != playerPed.skinned ? skinned : primitiveCount > playerPed.primitives))
        {
            GtaIV::ChassisOrigin(draw.World,skinned ? &BonesCurrent[draw.Bones] : nullptr,playerPed.centre);
            GtaIV::ChassisOrigin(previous->World,prior,playerPed.previous);
            playerPed.primitives = primitiveCount;
            playerPed.skinned = skinned;
        }
        const bool poseMoved = prior && PoseComparison.NeedsReplay(draw.Bones, previous->Bones,
            bSkinnedMotionVectors && bVertexTextureSupported, PartialMotion, [&]
            {
                return std::memcmp(prior, &BonesCurrent[draw.Bones], BoneFloats * sizeof(float)) != 0;
            });
        const bool wheelMoved = previous && draw.Wheel >= 0 && WheelsCurrent[draw.Wheel].Changed(WheelsPrevious[previous->Wheel]);
        const bool moved = worldMoved || poseMoved || wheelMoved;
        const bool playerTire = scope.playerVehicle && TireStats.tracing && (draw.Wheel >= 0 || skinnedTire);
        if (playerTire)
        {
            auto& counts = skinnedTire ? TireStats.playerSkinned : TireStats.playerRigid;
            ++counts.captured;
            counts.unmatched += !previous;
            counts.moving += moved;
        }
        if (!moved && !shadow)
        {
            decl->Release();
            indices->Release();
            SAFE_RELEASE(positionBuffer);
            return;
        }

        Capture capture;
        capture.Decl = decl;
        capture.Indices = indices;
        capture.Type = type;
        capture.BaseVertex = baseVertex;
        capture.MinIndex = minIndex;
        capture.NumVertices = numVertices;
        capture.StartIndex = startIndex;
        capture.PrimitiveCount = primitiveCount;
        capture.StreamCount = declInfo.Streams;
        capture.Skinned = skinned;
        capture.SingleBone = draw.Stream.singleBone;
        capture.PlayerTire = playerTire;
        capture.SkinnedTire = skinnedTire || (skinned && rim);
        capture.RigidRim = !skinned && rim;
        capture.Bones = draw.Bones;
        std::memcpy(capture.World, draw.World, sizeof(capture.World));

        capture.Streams[slot] = positionBuffer;
        capture.Offsets[slot] = positionOffset;
        capture.Strides[slot] = positionStride;
        for (uint32_t i = 0; i < capture.StreamCount; ++i)
        {
            if (i == slot) continue;
            if (FAILED(device->GetStreamSource(i, &capture.Streams[i], &capture.Offsets[i], &capture.Strides[i])))
            {
                if (moved) PartialMotion = true;
                capture.ReleaseBuffers();
                return;
            }
        }

        // Motion releases its references at G-buffer end. Shadows keep
        // theirs through deferred lighting.
        if (shadow)
        {
            if (moved) capture.RetainBuffers();
            PlayerShadowCaptures.Append(capture);
        }
        if (!moved) return;
        if (draw.Wheel >= 0)
        {
            capture.Wheel = draw.Wheel;
            capture.PrevWheel = previous->Wheel;
        }
        if ((draw.Wheel < 0 && FAILED(device->GetVertexShaderConstantF(8, capture.WorldViewProj, 4))) ||
            FAILED(device->GetRenderState(D3DRS_CULLMODE, &capture.CullMode)))
        {
            PartialMotion = true;
            capture.ReleaseBuffers();
            return;
        }
        capture.PrevBones = poseMoved ? previous->Bones : -1;
        std::memcpy(capture.PrevWorld, previous->World, sizeof(capture.PrevWorld));
        if (!SceneDepthSurface)
            device->GetDepthStencilSurface(&SceneDepthSurface);
        Captures.Append(capture);
    }

    // ---------------------------------------------------------------------------------------------
    // Draw hook on the real device

    static inline HRESULT(__stdcall* RealDrawIndexedPrimitive)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT) = nullptr;
    static inline void** HookedVTable = nullptr;

    static HRESULT __stdcall DrawIndexedPrimitive(IDirect3DDevice9* device, D3DPRIMITIVETYPE type, INT baseVertex, UINT minIndex, UINT numVertices, UINT startIndex, UINT primitiveCount)
    {
        if ((bCapturing || bCapturingPlayerShadow) && !bInternalDraw && !EntityStack.empty() && GetCurrentThreadId() == RenderThreadId)
            CaptureDraw(device, type, baseVertex, minIndex, numVertices, startIndex, primitiveCount);
        return RealDrawIndexedPrimitive(device, type, baseVertex, minIndex, numVertices, startIndex, primitiveCount);
    }

    static void InstallDrawHook()
    {
        auto device = RageDirect3DDevice9::GetRuntimeDevice();
        if (!device)
            return;

        auto vtable = *reinterpret_cast<void***>(device);
        constexpr auto DrawIndexedPrimitiveIndex = 82;
        if (vtable == HookedVTable)
            return;
        PatchVTable(vtable, DrawIndexedPrimitiveIndex, RealDrawIndexedPrimitive, &DrawIndexedPrimitive);
        HookedVTable = vtable;
    }

    // ---------------------------------------------------------------------------------------------
    // Render thread: motion vectors after the G-buffer pass

    // Camera motion writes only a quad. Replaying captured geometry also
    // changes higher streams and the vertex constants used by the poses.
    enum class DrawKind { Camera, Objects, PlayerShadow };
    static constexpr UINT MotionPixelRegisters = 6;

    using PoseSampler = PostFxPass::SavedSamplerRange<D3DVERTEXTEXTURESAMPLER0, 1>;

    struct StateBackup
    {
        IDirect3DDevice9* device;
        const UINT vsRegisters, streamCount;
        const bool saveBones;
        PostFxPass::SavedSamplerRange<0, 1> scene;
        PoseSampler poses;
        PostFxPass::SavedPixelConstants<0, MotionPixelRegisters> pixels;
        PostFxPass::SavedSceneDraw draw;
        IDirect3DVertexBuffer9* streams[MaxStreams]{};
        UINT offsets[MaxStreams]{}, strides[MaxStreams]{};
        static constexpr UINT WheelEnd = 21 + 2 * GtaIV::WheelPose::Registers;
        float vsConstants[WheelEnd * 4], vsBones[BoneFloats];
        bool saved;

        StateBackup(IDirect3DDevice9* dev, DrawKind kind, const CaptureBatch& batch) : device(dev),
            vsRegisters(kind == DrawKind::Objects ? (batch.wheels ? WheelEnd : batch.skinned ? 21u : 20u) :
                kind == DrawKind::PlayerShadow ? 12u : 0u),
            streamCount(batch.streams), saveBones(batch.skinned),
            scene(dev, kind == DrawKind::PlayerShadow ? 0u : 1u),
            poses(dev, kind == DrawKind::Objects && batch.previousPose ? 1u : 0u),
            pixels(dev, kind == DrawKind::PlayerShadow ? 0u : MotionPixelRegisters), draw(dev, kind != DrawKind::Camera),
            saved(draw && scene.saved && poses.saved && pixels.saved)
        {
            if (!saved || !vsRegisters) return;
            for (DWORD i = 1; i < streamCount; ++i)
                if (FAILED(device->GetStreamSource(i, &streams[i], &offsets[i], &strides[i]))) saved = false;
            if (FAILED(device->GetVertexShaderConstantF(0, vsConstants, vsRegisters)) ||
                (saveBones && FAILED(device->GetVertexShaderConstantF(64, vsBones, BoneTexels)))) saved = false;
        }

        ~StateBackup()
        {
            if (saved && vsRegisters)
            {
                for (DWORD i = 1; i < streamCount; ++i)
                    device->SetStreamSource(i, streams[i], offsets[i], strides[i]);
                device->SetVertexShaderConstantF(0, vsConstants, vsRegisters);
                if (saveBones) device->SetVertexShaderConstantF(64, vsBones, BoneTexels);
            }
            for (auto& stream : streams) SAFE_RELEASE(stream);
        }

        bool DetachSecondary() { return saved && draw.targets.DetachSecondary(); }
    };

    static bool DrawFullscreen(IDirect3DDevice9* device, float width, float height)
    {
        return SUCCEEDED(device->SetVertexShader(nullptr)) && SUCCEEDED(device->SetFVF(kScreenVertexFVF)) &&
            SUCCEEDED(ScreenQuad::Full(width, height).Draw(device));
    }

    // Render states of a plain fullscreen pass, StateBackup restores them
    static bool SetFullscreenStates(IDirect3DDevice9* device, DWORD colorWrite = 0x0F)
    {
        return SUCCEEDED(device->SetRenderState(D3DRS_ZENABLE, FALSE)) &&
            SUCCEEDED(device->SetRenderState(D3DRS_ZWRITEENABLE, FALSE)) &&
            SUCCEEDED(device->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE)) &&
            SUCCEEDED(device->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE)) &&
            SUCCEEDED(device->SetRenderState(D3DRS_STENCILENABLE, FALSE)) &&
            SUCCEEDED(device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE)) &&
            SUCCEEDED(device->SetRenderState(D3DRS_COLORWRITEENABLE, colorWrite)) &&
            SUCCEEDED(device->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE)) &&
            SUCCEEDED(device->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE)) &&
            SUCCEEDED(device->SetRenderState(D3DRS_FILLMODE, D3DFILL_SOLID)) &&
            SUCCEEDED(device->SetRenderState(D3DRS_CLIPPLANEENABLE, 0)) &&
            SUCCEEDED(device->SetRenderState(D3DRS_FOGENABLE, FALSE));
    }

    struct PassInput
    {
        DWORD sampler;
        IDirect3DBaseTexture9* texture;
        D3DTEXTUREFILTERTYPE filter = D3DTEXF_POINT;
    };

    struct FullscreenPass
    {
        IDirect3DSurface9* target;
        IDirect3DPixelShader9* shader;
        float width, height;
        const float* constants = nullptr;
        UINT registers = 0;
        IDirect3DSurface9* history = nullptr;
        bool additive = false;
    };

    // Only publish a history stamp after the draw actually wrote its target.
    template<UINT First = 0>
    static bool RunFullscreen(IDirect3DDevice9* device, const FullscreenPass& pass, std::initializer_list<PassInput> inputs)
    {
        if (!device || !pass.target || !pass.shader || (pass.registers && !pass.constants)) return false;
        constexpr DWORD slots = 5;
        DWORD mask = 0;
        for (const auto& input : inputs)
        {
            if (input.sampler >= slots) return false;
            mask |= 1u << input.sampler;
        }

        // Resolve can arrive through the game's caching wrapper. Read and restore
        // runtime state on the same interface used for the entire temporary draw.
        device = RageDirect3DDevice9::RealDevice(device);
        SavedVertexInput vertices(device);
        PostFxPass::SavedShaders shaders(device);
        PostFxPass::SavedPixelConstants<First, 7> constants(device, pass.registers);
        PostFxPass::SavedSamplerRange<0, slots> samplers(device, mask);
        if (!vertices || !shaders.saved || !constants.saved || !samplers.saved) return false;
        SavedFrameTargets targets(device);
        if (!targets.DetachSecondary() || FAILED(device->SetRenderTarget(0, pass.target))) return false;

        static constexpr PostFxPass::RenderStateValue historyWrites[] = { { D3DRS_COLORWRITEENABLE1, 0x0F } };
        std::optional<PostFxPass::AppliedRenderStates<1>> history;
        if (pass.history && (!history.emplace(device, historyWrites, PostFxPass::StateScope::DirectDraw) ||
            FAILED(device->SetRenderTarget(1, pass.history))))
            return false;
        for (const auto& input : inputs)
            if (!samplers.BindForDraw(input.sampler, input.texture, input.filter)) return false;
        if (FAILED(device->SetPixelShader(pass.shader)) ||
            (pass.registers && FAILED(device->SetPixelShaderConstantF(First, pass.constants, pass.registers))))
            return false;

        const auto draw = [&](const auto& states)
        {
            PostFxPass::AppliedRenderStates applied(device, states, PostFxPass::StateScope::DirectDraw);
            if (!applied) return false;
            const bool previous = bInternalDraw;
            bInternalDraw = true;
            const bool drawn = DrawFullscreen(device, pass.width, pass.height);
            bInternalDraw = previous;
            return drawn;
        };
        return pass.additive ? draw(PostFxPass::kAdditiveRGBStates) : draw(PostFxPass::kSSRRenderStates);
    }

    static void OnSceneEnd()
    {
        using namespace TemporalAA;

        bool capturing = bCapturing;
        bCapturing = bCapturingPlayerShadow = false;

        // A failed DXVK submission may precede the game's lost-device hook.
        // Skip GPU work (including grass buffer locks) but retire captured draws.
        auto device = rage::grcDevice::IsDeviceLost() || Upscaler::IsDxvkDeviceLost()
            ? nullptr : RageDirect3DDevice9::GetRuntimeDevice();
        IDirect3DSurface9* sceneDepth = nullptr;
        IDirect3DSurface9* writtenDepth = nullptr;
        if (device && OnGBufferBeforeMotion)
        {
            bInternalDraw = true;
            sceneDepth = OnGBufferBeforeMotion(device);
            bInternalDraw = false;
        }
        if (device && NeedsSceneResolve() && CurrentCamera.Valid && MotionReady())
        {
            bInternalDraw = true;
            {
                const bool objects = capturing && !Captures.draws.empty();
                StateBackup backup(device, objects ? DrawKind::Objects : DrawKind::Camera, Captures);
                if (ProfileMotion)
                    ProfileMotion(device, true);
                if (backup.DetachSecondary() && RenderCameraMotion(device, backup.scene, sceneDepth, writtenDepth))
                {
                    const bool replayed = !objects || RenderObjectMotion(device, backup.poses);
                    // The camera pass always writes a velocity texture. Only
                    // consecutive captures can identify moving receivers.
                    PartialMotion = PartialMotion || !capturing || !bReprojectObjects || !replayed;
                    MotionFrame = SceneFrame;
                }
                if (ProfileMotion)
                    ProfileMotion(device, false);
            }
            bInternalDraw = false;
        }

        if (device && OnGBufferEnd)
        {
            bInternalDraw = true;
            {
                PostFxPass::SavedSamplerRange<0, 1> sampler(device);
                PostFxPass::SavedSceneDraw backup(device);
                if (sampler.saved && backup)
                    OnGBufferEnd(device, writtenDepth, GetMotionVectors() ? MotionRT.Surface() : nullptr, backup.targets);
            }
            bInternalDraw = false;
        }

        EndCaptureCleanup();

        // Keep the draws of this frame for the next one. The records of the frame before are reused, their memory
        // kept; those of entities not drawn this frame go.
        ObjectCaptureFrame = capturing ? SceneFrame : 0;
        std::swap(EntitiesPrevious, EntitiesCurrent);
        for (auto it = EntitiesCurrent.begin(); it != EntitiesCurrent.end();)
        {
            auto drawn = EntitiesPrevious.find(it->first);
            if (drawn == EntitiesPrevious.end() || drawn->second.Draws.empty())
                it = EntitiesCurrent.erase(it);
            else
            {
                it->second.Clear();
                ++it;
            }
        }
        std::swap(BonesPrevious, BonesCurrent);
        BonesCurrent.clear();
        std::swap(WheelsPrevious, WheelsCurrent);
        WheelsCurrent.clear();
        PlayerShadowFrame = SceneFrame;
    }

    static inline uint32_t MotionFrame = 0;
    static inline bool PartialMotion = false;

    // A render-scale change can replace the G-buffer between passes.
    // Both gathers require one depth texel per history pixel.
    static IDirect3DTexture9* CurrentLogDepth()
    {
        const auto& camera = TemporalAA::CurrentCamera;
        if (static_cast<UINT>(camera.Width) != HistoryWidth || static_cast<UINT>(camera.Height) != HistoryHeight)
            return nullptr;
        auto* target = rage::grcTextureFactoryPC::GetRTByName("_DEFERRED_GBUFFER_3_");
        auto* texture = target ? target->mD3DTexture : nullptr;
        D3DSURFACE_DESC desc{};
        if (!texture || FAILED(texture->GetLevelDesc(0, &desc)) ||
            desc.Width != HistoryWidth || desc.Height != HistoryHeight)
            return nullptr;
        return texture;
    }

    static bool RenderCameraMotion(IDirect3DDevice9* device, PostFxPass::SavedSamplerRange<0, 1>& sampler,
        IDirect3DSurface9* sceneDepth, IDirect3DSurface9*& writtenDepth)
    {
        using namespace TemporalAA;

        auto* logDepth = CurrentLogDepth();
        if (!logDepth) return false;

        auto& camera = CurrentCamera;
        float constants[MotionPixelRegisters * 4]{};
        if (StationaryCamera())
            constants[5] = 1.0f;
        else
        {
            auto reproject = camera.InverseView * MotionCamera().ViewProjectionNoJitter;
            RenderScene::PrepareCameraReprojection(reproject.m, camera.ProjectionNoJitter.m, camera.Near);
            if (!reproject.FitsShader()) return false;
            reproject.To(&constants[8]);
            // Both the ray and its current endpoint use unjittered NDC.
            // ScreenQuad samples texel centres, geometry covers integer pixels.
            const GtaIV::D3D9Raster raster(camera.Width, camera.Height);
            constants[0] = 2.0f;
            constants[1] = -2.0f;
            constants[2] = -1.0f + (camera.JitterNdc[0] - raster.x);
            constants[3] =  1.0f + (camera.JitterNdc[1] - raster.y);
        }
        constants[4] = camera.Far / (camera.Far - camera.Near);
        constants[6] = camera.LogDepthRange;
        constants[7] = 1e-5f / camera.Near;

        // The same depth, as standard [0, 1] depth, for the resolve, DLAA and FSR, into the second target: both are
        // the render size and 32 bits a pixel
        if (FAILED(device->SetRenderTarget(0, MotionRT.Surface())) || FAILED(device->SetRenderTarget(1, DepthRT.Surface())))
            return false;
        const bool ready = SetFullscreenStates(device, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN) &&
            SUCCEEDED(device->SetRenderState(D3DRS_COLORWRITEENABLE1, 0x0F)) &&
            sampler.BindForDraw(0, logDepth, D3DTEXF_POINT) &&
            SUCCEEDED(device->SetPixelShaderConstantF(0, constants, MotionPixelRegisters));
        const auto draw = [&](IDirect3DPixelShader9* shader)
        {
            return SUCCEEDED(device->SetPixelShader(shader)) &&
                DrawFullscreen(device, static_cast<float>(HistoryWidth), static_cast<float>(HistoryHeight));
        };

        // Preserve the original log depth for screen-space effects from the same point sample.
        // Leave the two-output path available during resizes and on devices that refuse the extra MRT.
        bool combined = false;
        D3DSURFACE_DESC desc{};
        if (ready && CameraMotionDepthPS && sceneDepth && SUCCEEDED(sceneDepth->GetDesc(&desc)) &&
            desc.Width == HistoryWidth && desc.Height == HistoryHeight &&
            desc.Format == D3DFMT_R32F && desc.MultiSampleType == D3DMULTISAMPLE_NONE)
        {
            static constexpr PostFxPass::RenderStateValue writeDepth[] = { { D3DRS_COLORWRITEENABLE2, 0x0F } };
            PostFxPass::AppliedRenderStates writes(device, writeDepth, PostFxPass::StateScope::DirectDraw);
            if (writes && SUCCEEDED(device->SetRenderTarget(2, sceneDepth)))
            {
                combined = draw(CameraMotionDepthPS);
                if (FAILED(device->SetRenderTarget(2, nullptr))) return false;
            }
        }
        const bool drawn = combined || (ready && draw(CameraMotionPS));
        const HRESULT detach = device->SetRenderTarget(1, nullptr);
        const HRESULT unbind = device->SetTexture(0, nullptr);
        if (!drawn || FAILED(detach) || FAILED(unbind)) return false;
        if (combined) writtenDepth = sceneDepth;
        return true;
    }

    // A row per distinct previous palette used by moving parts. Submeshes
    // can still reuse a row after the texture fills up.
    static inline IDirect3DSurface9* BoneUpload = nullptr;

    static bool UploadPreviousBones(IDirect3DDevice9* device, PoseSampler& sampler, bool stabilizeTires)
    {
        if (!bVertexTextureSupported || BonesPrevious.empty())
            return false;

        static std::vector<GtaIV::MotionPaletteRows> rowByPose;
        rowByPose.assign(BonesPrevious.size() / BoneFloats, GtaIV::MotionPaletteRows{});
        if (!BoneRT.Ensure(device, BoneTexels, BoneRows, D3DFMT_A32B32G32R32F)) return false;
        if (!BoneUpload && FAILED(device->CreateOffscreenPlainSurface(BoneTexels, BoneRows,
            D3DFMT_A32B32G32R32F, D3DPOOL_SYSTEMMEM, &BoneUpload, nullptr))) return false;
        D3DLOCKED_RECT locked{};
        if (!BoneUpload || FAILED(BoneUpload->LockRect(&locked, nullptr, 0))) return false;
        const auto writeRow = [&](int32_t row, const float* data) {
            std::memcpy(static_cast<uint8_t*>(locked.pBits) + row * locked.Pitch, data, BoneFloats * sizeof(float));
        };

        const bool adjust = stabilizeTires && Captures.tirePalettes;
        int32_t rows = 0;
        for (auto& capture : Captures.draws)
        {
            if (capture.PrevBones < 0) continue;
            auto& palette = rowByPose[capture.PrevBones / BoneFloats];
            const int32_t current = adjust && capture.SkinnedTire ? capture.Bones : -1;
            if (palette.Reserve(current, rows, BoneRows))
                writeRow(palette.Base(), &BonesPrevious[capture.PrevBones]);
            capture.BoneRow = palette.Base();
        }
        if (adjust)
        {
            for (auto& capture : Captures.draws)
            {
                if (!capture.SkinnedTire || capture.BoneRow < 0) continue;
                auto& palette = rowByPose[capture.PrevBones / BoneFloats];
                const auto row = palette.TireRow(capture.Bones, rows, BoneRows, [&](int32_t dest, bool exclusive) {
                    // Work on a private copy. Never read a locked upload surface.
                    float replay[BoneFloats];
                    std::memcpy(replay, &BonesPrevious[capture.PrevBones], sizeof(replay));
                    const bool changed = GtaIV::StabilizeTirePalette(replay, &BonesCurrent[capture.Bones]);
                    if (exclusive || changed) writeRow(dest, replay);
                    return changed;
                });
                if (row >= 0)
                {
                    capture.BoneRow = row;
                    capture.AdjustedTirePalette = true;
                }
            }
        }
        if (FAILED(BoneUpload->UnlockRect()) || !rows) return false;

        const RECT rect = { 0, 0, BoneTexels, rows };
        const POINT origin = { 0, 0 };
        const HRESULT uploaded = device->UpdateSurface(BoneUpload, &rect, BoneRT.Surface(), &origin);
        return SUCCEEDED(uploaded) && sampler.BindForDraw(D3DVERTEXTEXTURESAMPLER0, BoneRT.Texture(), D3DTEXF_POINT);
    }

    // Rigid draws and the head proxy leave c64 and above untouched.
    static bool BindBonePalette(IDirect3DDevice9* device, const std::vector<float>& pool, int32_t offset,
        RenderScene::DrawBinding<int32_t>& bound)
    {
        if (offset < 0 || size_t(offset) + BoneFloats > pool.size()) return false;
        return bound.Set(offset, [device,&pool](int32_t index) {
            return SUCCEEDED(device->SetVertexShaderConstantF(64, &pool[index], BoneTexels));
        });
    }

    static bool RenderObjectMotion(IDirect3DDevice9* device, PoseSampler& sampler)
    {
        using namespace TemporalAA;

        // RenderCameraMotion left the motion target and viewport bound.
        if (!SceneDepthSurface || FAILED(device->SetDepthStencilSurface(SceneDepthSurface)))
            return false;

        auto& camera = CurrentCamera;

        float eye[3], viewProjections[8 * 4];
        MotionProjections(eye, viewProjections, viewProjections + 16);

        float depthParams[4] =
        {
            1.0f / camera.Near,
            1.0f / camera.LogDepthRange,
            fObjectDepthBias,
            0.0f,
        };

        if (FAILED(device->SetRenderState(D3DRS_ZENABLE, TRUE)) ||
            FAILED(device->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL)) ||
            FAILED(device->SetRenderState(D3DRS_DEPTHBIAS, 0)) ||
            FAILED(device->SetRenderState(D3DRS_SLOPESCALEDEPTHBIAS, 0)) ||
            FAILED(device->SetPixelShader(VelocityPS)) ||
            FAILED(device->SetPixelShaderConstantF(0, depthParams, 1)) ||
            FAILED(device->SetVertexShaderConstantF(12, viewProjections, 8)))
            return false;

        const bool stabilizeTires = (Captures.wheels || Captures.rigidRims || Captures.tirePalettes) && FrameGeneration::UsesHudLess();
        const bool previousReady = Captures.previousPose && bSkinnedMotionVectors && UploadPreviousBones(device, sampler, stabilizeTires);
        size_t drawn = 0;
        ReplayBindings boundGeometry;
        RenderScene::DrawBinding<DWORD> boundCull;
        RenderScene::DrawBinding<int32_t> boundRow, boundPose;
        int32_t boundWheel = -1, boundPrevWheel = -1;
        bool stabilized = false;
        // Only wheel draws write c21..c42. Tyre and rim submeshes can
        // share either endpoint, even across a rigid or skinned draw.
        const auto bindWheel = [&](UINT reg, const auto& pool, int32_t index, int32_t& bound,
            const GtaIV::WheelPose* current = nullptr)
        {
            if (index < 0 || size_t(index) >= pool.size()) return false;
            if (index == bound) return true;
            bound = -1;
            const auto* pose = &pool[index];
            std::optional<GtaIV::WheelPose> adjusted;
            if (current)
            {
                pose = &adjusted.emplace(*pose);
                stabilized = adjusted->StabilizeSpin(*current);
            }
            if (FAILED(device->SetVertexShaderConstantF(reg, pose->data, GtaIV::WheelPose::Registers)))
                return false;
            bound = index;
            return true;
        };
        for (auto& capture : Captures.draws)
        {
            if (!capture.BindGeometry(device, boundGeometry) ||
                !boundCull.Set(capture.CullMode, [device](DWORD mode) {
                    return SUCCEEDED(device->SetRenderState(D3DRS_CULLMODE, mode));
                })) continue;

            if (capture.Wheel >= 0)
            {
                // Both transforms and both WVPs come from the original
                // draw. Keep the currently bound skinned palette intact.
                constexpr UINT rows = GtaIV::WheelPose::Registers;
                // A spin correction depends on both endpoints, even when
                // two parts have the same previous upload.
                if (stabilizeTires && capture.Wheel != boundWheel) boundPrevWheel = -1;
                if (bindWheel(21, WheelsCurrent, capture.Wheel, boundWheel) &&
                    bindWheel(21 + rows, WheelsPrevious, capture.PrevWheel, boundPrevWheel,
                        stabilizeTires ? &WheelsCurrent[capture.Wheel] : nullptr) &&
                    boundGeometry.BindShader(device, VelocityWheelVS) && capture.Draw(device))
                {
                    ++drawn;
                    if (TireStats.tracing)
                    {
                        ++TireStats.replayed;
                        TireStats.stabilized += stabilized;
                        if (capture.PlayerTire)
                        {
                            ++TireStats.playerRigid.replayed;
                            TireStats.playerRigid.adjusted += stabilized;
                        }
                    }
                    static bool reported = false;
                    if (stabilized && !reported)
                    {
                        FusionLog::Write("FrameGeneration", "Motion", "First rigid tyre replay with stabilized spin");
                        reported = true;
                    }
                }
                continue;
            }

            float poses[48];
            std::memcpy(poses, capture.World, sizeof(capture.World));
            std::memcpy(poses + 16, capture.PrevWorld, sizeof(capture.PrevWorld));
            if (stabilizeTires && capture.RigidRim)
            {
                GtaIV::WheelPose currentRim, previousRim;
                std::memcpy(currentRim.data, capture.World, sizeof(capture.World));
                std::memcpy(previousRim.data, capture.PrevWorld, sizeof(capture.PrevWorld));
                if (previousRim.StabilizeSpin(currentRim))
                    std::memcpy(poses + 16, previousRim.data, sizeof(capture.PrevWorld));
            }
            for (int axis = 0; axis < 3; ++axis)
            {
                poses[12 + axis] -= eye[axis];
                poses[28 + axis] -= eye[axis];
            }
            std::memcpy(poses + 32, capture.WorldViewProj, sizeof(capture.WorldViewProj));
            if (FAILED(device->SetVertexShaderConstantF(0, poses, 12))) continue;

            if (capture.Skinned)
            {
                // Rigid and wheel uploads leave c20 untouched. A missing
                // atlas uses the same current-pose fallback for every row.
                if (!boundRow.Set(previousReady ? capture.BoneRow : -1, [device](int32_t row) {
                    const float boneParams[4] = {
                        (static_cast<float>(std::max(row, 0)) + 0.5f) / static_cast<float>(BoneRows),
                        1.0f / static_cast<float>(BoneTexels), row >= 0 ? 1.0f : 0.0f, 0.0f
                    };
                    return SUCCEEDED(device->SetVertexShaderConstantF(20, boneParams, 1));
                })) continue;
                auto* shader = capture.SingleBone ? VelocitySingleBoneVS : VelocitySkinnedVS;
                if (!BindBonePalette(device, BonesCurrent, capture.Bones, boundPose) ||
                    !boundGeometry.BindShader(device, shader)) continue;
            }
            else if (!boundGeometry.BindShader(device, VelocityRigidVS)) continue;

            if (capture.Draw(device) && (capture.PrevBones < 0 || (previousReady && capture.BoneRow >= 0)))
            {
                ++drawn;
                if (capture.PlayerTire)
                {
                    ++TireStats.playerSkinned.replayed;
                    TireStats.playerSkinned.adjusted += capture.PrevBones >= 0;
                    TireStats.playerTirePalettes += capture.AdjustedTirePalette;
                }
            }
        }

        if (Captures.previousPose) device->SetTexture(D3DVERTEXTEXTURESAMPLER0, nullptr);
        return drawn == Captures.draws.size();
    }

    static bool RenderPlayerShadowAtlas(IDirect3DDevice9* device, TemporalAA::PlayerShadowTileRequest* tiles, uint32_t count,
        bool drawHeadProxy, const float headPos[3])
    {
        if (!device || !tiles || !count || PlayerShadowCaptures.draws.empty() ||
            !PlayerShadowFrame || PlayerShadowFrame != TemporalAA::SceneFrame)
            return false;
        device = RageDirect3DDevice9::RealDevice(device);
        if (!PlayerShadowRigidVS || !PlayerShadowSkinnedVS || !PlayerShadowPS)
            LoadShaders(device);
        if (!PlayerShadowRigidVS || !PlayerShadowSkinnedVS || !PlayerShadowPS)
            return false;
        constexpr UINT AtlasW = 1024, AtlasH = 512, TileW = 256, TileH = 256;
        if (!PlayerShadowTex)
        {
            if (FAILED(device->CreateTexture(AtlasW, AtlasH, 1, D3DUSAGE_RENDERTARGET, D3DFMT_R32F, D3DPOOL_DEFAULT, &PlayerShadowTex, nullptr)))
                return false;
        }
        if (!PlayerShadowDS)
        {
            if (FAILED(device->CreateDepthStencilSurface(AtlasW, AtlasH, D3DFMT_D24S8, D3DMULTISAMPLE_NONE, 0, TRUE, &PlayerShadowDS, nullptr)))
                return false;
        }
        IDirect3DSurface9* atlasSurf = nullptr;
        if (FAILED(PlayerShadowTex->GetSurfaceLevel(0, &atlasSurf)) || !atlasSurf)
            return false;

        StateBackup backup(device, DrawKind::PlayerShadow, PlayerShadowCaptures);
        const bool bound = backup.DetachSecondary() &&
            SUCCEEDED(device->SetRenderTarget(0, atlasSurf)) && SUCCEEDED(device->SetDepthStencilSurface(PlayerShadowDS));
        atlasSurf->Release();
        D3DVIEWPORT9 fullVP{ 0, 0, AtlasW, AtlasH, 0.0f, 1.0f };
        if (!bound || FAILED(device->SetViewport(&fullVP)) || !SetFullscreenStates(device, D3DCOLORWRITEENABLE_RED) ||
            FAILED(device->SetRenderState(D3DRS_ZENABLE, TRUE)) || FAILED(device->SetRenderState(D3DRS_ZWRITEENABLE, TRUE)) ||
            FAILED(device->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL)) ||
            FAILED(device->SetRenderState(D3DRS_DEPTHBIAS, 0)) || FAILED(device->SetRenderState(D3DRS_SLOPESCALEDEPTHBIAS, 0)) ||
            FAILED(device->SetPixelShader(PlayerShadowPS)) ||
            FAILED(device->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0, 1.0f, 0)))
            return false;

        bInternalDraw = true;
        bool anyRendered = false;
        RenderScene::DrawBinding<int32_t> boundPose;
        const uint32_t tileCount = std::min<uint32_t>(count, 8);
        for (uint32_t k = 0; k < tileCount; ++k)
        {
            auto& req = tiles[k];
            req.Rendered = false;
            const float dx = req.PlayerCentre[0] - req.LightPos[0];
            const float dy = req.PlayerCentre[1] - req.LightPos[1];
            const float dz = req.PlayerCentre[2] - req.LightPos[2];
            const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (!std::isfinite(dist) || dist < 0.25f || !std::isfinite(req.PlayerRadius))
                continue;
            const float fx = dx / dist, fy = dy / dist, fz = dz / dist;
            // Choose world up not parallel to forward
            const float ux = std::abs(fz) < 0.98f ? 0.0f : 1.0f;
            const float uy = 0.0f;
            const float uz = std::abs(fz) < 0.98f ? 1.0f : 0.0f;
            // right = normalize(cross(up, fwd)) for LH view (X right, Y up, Z forward)
            float rx = uy * fz - uz * fy;
            float ry = uz * fx - ux * fz;
            float rz = ux * fy - uy * fx;
            const float rlen = std::sqrt(rx * rx + ry * ry + rz * rz);
            if (rlen < 1e-5f)
                continue;
            rx /= rlen; ry /= rlen; rz /= rlen;
            // camUp = cross(fwd, right)
            const float cux = fy * rz - fz * ry;
            const float cuy = fz * rx - fx * rz;
            const float cuz = fx * ry - fy * rx;

            const float radius = std::clamp(req.PlayerRadius, 0.8f, 1.8f);
            const float tanHalf = std::clamp(radius / std::sqrt(std::max(dist * dist - radius * radius, 0.25f)), 0.08f, 1.5f);
            const float sx = 1.0f / tanHalf;
            const float sy = 1.0f / tanHalf;
            const float zn = std::max(0.05f, dist - radius - 0.15f);
            const float zf = dist + radius + 0.5f;
            const float sz = zf / (zf - zn);
            const float tz = -zn * sz;

            const float dotRL = rx * req.LightPos[0] + ry * req.LightPos[1] + rz * req.LightPos[2];
            const float dotUL = cux * req.LightPos[0] + cuy * req.LightPos[1] + cuz * req.LightPos[2];
            const float dotFL = fx * req.LightPos[0] + fy * req.LightPos[1] + fz * req.LightPos[2];

            // Row-vector ViewProj (clip = mul(float4(world, 1), vp)):
            // col 0 = (rx*sx, ry*sx, rz*sx, -dotRL*sx)
            // col 1 = (cux*sy, cuy*sy, cuz*sy, -dotUL*sy)
            // col 2 = (fx*sz, fy*sz, fz*sz, -dotFL*sz + tz)
            // col 3 = (fx, fy, fz, -dotFL)
            const float vp[16] =
            {
                rx * sx,    cux * sy,   fx * sz,        fx,
                ry * sx,    cuy * sy,   fy * sz,        fy,
                rz * sx,    cuz * sy,   fz * sz,        fz,
                -dotRL * sx, -dotUL * sy, -dotFL * sz + tz, -dotFL
            };

            // Use the same clip W for projection, stored depth and the deferred comparison.
            for (int i = 0; i < 4; ++i)
            {
                const float w = vp[i * 4 + 3];
                req.OutRow0[i] = 0.5f * (w + vp[i * 4]);
                req.OutRow1[i] = 0.5f * (w - vp[i * 4 + 1]);
                req.OutRow2[i] = w;
            }
            req.OutTileOrigin[0] = float(k & 3u) * 0.25f;
            req.OutTileOrigin[1] = float(k >> 2) * 0.5f;

            D3DVIEWPORT9 tileVP{ (k & 3u) * TileW, (k >> 2) * TileH, TileW, TileH, 0.0f, 1.0f };
            if (FAILED(device->SetViewport(&tileVP)) || FAILED(device->SetVertexShaderConstantF(8, vp, 4)))
                continue;

            // Incomplete tiles must leave the capsule fallback active for this light.
            bool complete = true;
            // The head proxy can replace the declaration and clear stream
            // zero and the index buffer at the end of the preceding tile.
            ReplayBindings boundGeometry;
            for (const auto& capture : PlayerShadowCaptures.draws)
            {
                if (!capture.BindGeometry(device, boundGeometry) || FAILED(device->SetVertexShaderConstantF(0, capture.World, 4)) ||
                    (capture.Skinned && !BindBonePalette(device, BonesPrevious, capture.Bones, boundPose)) ||
                    !boundGeometry.BindShader(device, capture.Skinned ? PlayerShadowSkinnedVS : PlayerShadowRigidVS) ||
                    !capture.Draw(device))
                {
                    complete = false;
                    break;
                }
            }
            if (!complete) continue;

            // In first-person mode the head components are hidden during G-buffer, so draw a small head octahedron proxy.
            if (drawHeadProxy && headPos)
            {
                constexpr float r = 0.115f, h = r * 1.15f;
                static constexpr float vertices[][3] =
                {
                    { r, 0, 0 }, { -r, 0, 0 }, { 0, r, 0 }, { 0, -r, 0 }, { 0, 0, h }, { 0, 0, -h }
                };
                static constexpr uint16_t indices[] =
                {
                    4, 0, 2, 4, 2, 1, 4, 1, 3, 4, 3, 0,
                    5, 2, 0, 5, 1, 2, 5, 3, 1, 5, 0, 3
                };
                const float world[16] = { 1,0,0,0, 0,1,0,0, 0,0,1,0, headPos[0],headPos[1],headPos[2],1 };
                if (FAILED(device->SetVertexShaderConstantF(0, world, 4)) ||
                    FAILED(device->SetVertexShader(PlayerShadowRigidVS)) || FAILED(device->SetFVF(D3DFVF_XYZ)) ||
                    FAILED(device->DrawIndexedPrimitiveUP(D3DPT_TRIANGLELIST, 0, 6, 8, indices,
                        D3DFMT_INDEX16, vertices, sizeof(vertices[0]))))
                    continue;
            }
            req.Rendered = true;
            anyRendered = true;
        }

        bInternalDraw = false;
        return anyRendered;
    }

    static IDirect3DTexture9* GetPlayerShadowAtlas()
    {
        return PlayerShadowTex;
    }

    // ---------------------------------------------------------------------------------------------
    // Render thread, right after the fog pass of the scene

    static void CaptureOpaque()
    {
        using namespace TemporalAA;

        if (!bReactiveMask || !OpaqueLumaPS || OpaqueFrame == SceneFrame || MotionFrame != SceneFrame)
            return;
        // Only local TAA needs the luminance without the helper. A cut
        // or a missing history leaves no previous color to blend.
        const auto mode = GetMode();
        const bool localBlend = mode == Mode::TAA && !RenderScale::IsActive() &&
            RenderScene::TemporalMaskCanRaiseWeight(fCurrentWeightMin, fReactiveScale, fReactiveMax) &&
            CanReproject(ColorHistory.written);
        // FSR and DXR use the mask independently of local TAA history.
        const bool dlssWithRays = mode == Mode::DLAA && Upscaler::RayTracingAvailableAndRequested();
        if (!localBlend && !(ReactivePS && (NativeRayTracing || mode == Mode::FSR || dlssWithRays)))
            return;

        auto device = RageDirect3DDevice9::GetRuntimeDevice();
        if (!device)
            return;

        // The fog was drawn into the scene target
        IDirect3DSurface9* sceneSurface = nullptr;
        IDirect3DTexture9* sceneTexture = nullptr;
        D3DSURFACE_DESC sceneDesc{};
        if (SUCCEEDED(device->GetRenderTarget(0, &sceneSurface)) && sceneSurface &&
            SUCCEEDED(sceneSurface->GetDesc(&sceneDesc)) &&
            sceneDesc.Width == HistoryWidth && sceneDesc.Height == HistoryHeight &&
            SUCCEEDED(sceneSurface->GetContainer(__uuidof(IDirect3DTexture9), reinterpret_cast<void**>(&sceneTexture))) &&
            sceneTexture && OpaqueRT.Ensure(device, HistoryWidth, HistoryHeight, D3DFMT_R16F) &&
            RunFullscreen(device, { OpaqueRT.Surface(), OpaqueLumaPS, float(HistoryWidth), float(HistoryHeight) }, { { 0, sceneTexture } }))
            OpaqueFrame = SceneFrame;

        SAFE_RELEASE(sceneTexture);
        SAFE_RELEASE(sceneSurface);
    }

    static bool IsOpaqueReady()
    {
        return bReactiveMask && OpaqueRT.Current() && OpaqueFrame && OpaqueFrame == TemporalAA::SceneFrame;
    }

    // Reactive mask for FSR and DXR, on the post-processing device
    static IDirect3DTexture9* RenderReactive(IDirect3DDevice9* device, IDirect3DTexture9* scene)
    {
        if (!IsOpaqueReady() || !ReactivePS || !ReactiveRT.Ensure(device, HistoryWidth, HistoryHeight, D3DFMT_R16F))
            return nullptr;

        const float constants[4] = { fReactiveScale, fReactiveMax, 0.0f, 0.0f };
        const bool drawn = RunFullscreen(device,
            { ReactiveRT.Surface(), ReactivePS, float(HistoryWidth), float(HistoryHeight), constants, 1 },
            { { 0, scene }, { 1, OpaqueRT.Texture() } });
        return drawn ? ReactiveRT.Texture() : nullptr;
    }

    // ---------------------------------------------------------------------------------------------
    // Render-thread resources. Keep short weather and menu transitions cheap.

    static IDirect3DDevice9* RealDevice()
    {
        return RageDirect3DDevice9::GetRuntimeDevice();
    }

    static void RetireSceneTargets()
    {
        MotionRT.RetireIfIdle();
        DepthRT.RetireIfIdle();
        ReactiveRT.RetireIfIdle();
        SceneCopy.RetireIfIdle();
        RainLayer.RetireIfIdle();
        OpaqueRT.RetireIfIdle();
        ColorHistory.RetireIfIdle();
        DepthHistory.RetireIfIdle();
        if (BoneRT.RetireIfIdle()) SAFE_RELEASE(BoneUpload);
    }

    // ---------------------------------------------------------------------------------------------
    // Rain after the resolve, render thread
    //
    // CRain::Render draws the rain, the last of the visual effects. While the resolve runs, the scene is copied and the
    // rain drawn into the copy; the difference to the scene becomes the layer, at the render size, and the scene goes
    // on without the rain. The resolve adds the layer to its result, moved back by the jitter the rain was drawn with,
    // or to the scene when it did not resolve.

    static inline SafetyHookInline shRenderRain{};
    static inline uint32_t RainFrame = 0; // SceneFrame of the layer, 0 once it was added

    static void __fastcall RenderRain(float* rain, void* edx)
    {
        if (!rain || !(*rain > 0.0f) || !DrawSeparateRain(rain))
            shRenderRain.unsafe_thiscall(rain);
    }

    // False means the original game draw has not yet run.
    static bool DrawSeparateRain(float* rain)
    {
        using namespace TemporalAA;
        if (!bRainLayer || !RainLayerPS || !RainCompositePS || !IsJitterActive() ||
            !SceneFrame || MotionFrame != SceneFrame || RainFrame == SceneFrame)
            return false;
        auto device = RealDevice();
        if (!device || rage::grcDevice::IsDeviceLost() || Upscaler::IsDxvkDeviceLost()) return false;

        SavedFrameTargets targets(device);
        auto* scene = targets.Primary();
        D3DSURFACE_DESC desc{};
        if (!targets || FAILED(scene->GetDesc(&desc)) || desc.Width != HistoryWidth || desc.Height != HistoryHeight ||
            desc.MultiSampleType != D3DMULTISAMPLE_NONE ||
            !SceneCopy.Ensure(device, desc.Width, desc.Height, desc.Format) || scene == SceneCopy.Surface() ||
            !RainLayer.Ensure(device, desc.Width, desc.Height, D3DFMT_A16B16G16R16F) ||
            FAILED(device->StretchRect(scene, nullptr, SceneCopy.Surface(), nullptr, D3DTEXF_POINT)))
        {
            targets.Discard();
            return false;
        }
        if (!targets.RedirectPrimary(SceneCopy.Surface())) return false;

        scene->AddRef();
        shRenderRain.unsafe_thiscall(rain);
        const bool restored = targets.Restore();
        IDirect3DTexture9* sceneTexture = nullptr;
        const bool drawn = restored && RainLayer.Current() && SceneCopy.Current() &&
            !rage::grcDevice::IsDeviceLost() && !Upscaler::IsDxvkDeviceLost() &&
            SUCCEEDED(scene->GetContainer(__uuidof(IDirect3DTexture9), reinterpret_cast<void**>(&sceneTexture))) &&
            sceneTexture && RunFullscreen(device, { RainLayer.Surface(), RainLayerPS, float(desc.Width), float(desc.Height) },
                { { 0, SceneCopy.Texture() }, { 1, sceneTexture } });
        SAFE_RELEASE(sceneTexture);
        if (drawn)
            RainFrame = SceneFrame;
        else if (SceneCopy.Current() && !rage::grcDevice::IsDeviceLost() && !Upscaler::IsDxvkDeviceLost())
            device->StretchRect(SceneCopy.Surface(), nullptr, scene, nullptr, D3DTEXF_POINT);
        scene->Release();
        return true;
    }

    // Adds the layer to target: the resolved picture, at any size, or the scene that was not resolved
    static void AddRain(IDirect3DSurface9* target, bool resolved)
    {
        using namespace TemporalAA;

        if (!RainFrame || RainFrame != SceneFrame || !RainLayer.Current() || !target)
            return;
        auto device = RealDevice();
        D3DSURFACE_DESC desc{};
        if (!device || FAILED(target->GetDesc(&desc)))
            return;

        // The rain was drawn with the jitter, which the resolved picture no longer has
        float offset[4] =
        {
            resolved ? CurrentCamera.JitterPixels[0] / static_cast<float>(HistoryWidth) : 0.0f,
            resolved ? CurrentCamera.JitterPixels[1] / static_cast<float>(HistoryHeight) : 0.0f,
            0.0f, 0.0f,
        };

        const bool resample = resolved || desc.Width != HistoryWidth || desc.Height != HistoryHeight;
        if (RunFullscreen(device, { target, RainCompositePS, float(desc.Width), float(desc.Height), offset, 1, nullptr, true },
            { { 0, RainLayer.Texture(), resample ? D3DTEXF_LINEAR : D3DTEXF_POINT } }))
            RainFrame = 0;
    }

    // ---------------------------------------------------------------------------------------------
    // Stipple before the resolve, render thread
    //
    // Fading objects are drawn stippled, a pattern of pixels, and PostFX's stipple filter smooths it. The resolve, DLAA
    // and FSR used to come first and kept the pattern, or blurred it into a shimmer that left the filter nothing to find.
    // With them the filter runs on the scene at the render size, before they do, into the copy, which the resolve
    // then reads; the scene itself gets it only when nothing resolved it (KeepStipple).

    static inline uint32_t StippleFrame = 0;    // SceneFrame the scene was filtered in

    static IDirect3DTexture9* FilterStipple(IDirect3DTexture9* scene, IDirect3DPixelShader9* filter)
    {
        using namespace TemporalAA;

        if (!scene || scene == SceneCopy.Texture() || !filter || StippleFrame == SceneFrame)
            return nullptr;
        auto device = RealDevice();
        // GBUFFER_2.w marks the stippled pixels, which the filter keeps to with Definition on (c223.z)
        auto gbuffer2 = rage::grcTextureFactoryPC::GetRTByName("_DEFERRED_GBUFFER_2_");
        if (!device || !gbuffer2 || !gbuffer2->mD3DTexture)
            return nullptr;

        D3DSURFACE_DESC desc{};
        if (FAILED(scene->GetLevelDesc(0, &desc))) return nullptr;
        if (!SceneCopy.Ensure(device, desc.Width, desc.Height, desc.Format)) return nullptr;

        const float width = float(desc.Width), height = float(desc.Height);
        const float texelSize[4] = { 1.0f / width, 1.0f / height, width, height };
        // The filter reads its neighbours half a texel off, two texels at once.
        if (!RunFullscreen<76>(device, { SceneCopy.Surface(), filter, width, height, texelSize, 1 },
            { { 0, gbuffer2->mD3DTexture }, { 2, scene, D3DTEXF_LINEAR } })) return nullptr;
        StippleFrame = SceneFrame;
        return SceneCopy.Texture();
    }

    // The filtered copy into the scene, for a scene nothing resolved
    static void KeepStipple(IDirect3DSurface9* scene)
    {
        auto device = RealDevice();
        if (!device || !scene || !SceneCopy.Current() || StippleFrame != TemporalAA::SceneFrame ||
            (scene != SceneCopy.Surface() && FAILED(device->StretchRect(SceneCopy.Surface(), nullptr, scene, nullptr, D3DTEXF_NONE))))
            StippleFrame = 0;
    }

    // ---------------------------------------------------------------------------------------------
    // Steady depth, render thread, right after the fog pass
    //
    // The logarithmic depth of _DEFERRED_GBUFFER_3_, on edges blended with its reprojected history clamped to the
    // neighbourhood, so it holds still where the jitter flips it between two surfaces. The coronas test their
    // occlusion against it at a dozen points around their centre, which made the partly hidden ones flicker; depth of
    // field and sun shafts read it after the resolve.

    static inline SafetyHookInline shRenderCoronas{};

    static void StabilizeDepth()
    {
        using namespace TemporalAA;

        if (!bSteadyDepth || !SteadyDepthPS || !IsJitterActive() || DepthHistory.written == SceneFrame || MotionFrame != SceneFrame || !CurrentCamera.Valid)
            return;
        if (!MotionRT.Current()) return;
        auto device = RealDevice();
        auto* logDepth = CurrentLogDepth();
        if (!logDepth || !DepthHistory.Ensure(device, HistoryWidth, HistoryHeight, D3DFMT_R32F))
            return;

        const bool historyValid = CanReproject(DepthHistory.written);
        const auto history = historyValid
            ? RenderScene::LogDepthHistory(PreviousCamera.Near, PreviousCamera.LogDepthRange,
                                           CurrentCamera.Near, CurrentCamera.LogDepthRange)
            : RenderScene::LogDepthTransform{};
        auto width = static_cast<float>(HistoryWidth);
        auto height = static_cast<float>(HistoryHeight);
        // A neighbourhood more than 2% of the distance deep is an edge
        auto edge = std::log2(1.02f) / CurrentCamera.LogDepthRange;
        float constants[3 * 4] =
        {
            1.0f / width, 1.0f / height, width, height,
            0.1f, 0.5f, 0.25f, historyValid ? 1.0f : 0.0f,
            edge, history.scale, history.bias, 0.0f,
        };

        const bool drawn = RunFullscreen(device, { DepthHistory.Next(), SteadyDepthPS, width, height, constants, 3 },
            { { 0, logDepth }, { 1, DepthHistory.Previous() }, { 2, MotionRT.Texture() } });
        if (drawn) DepthHistory.Commit();
    }

    static IDirect3DTexture9* GetSteadyDepth()
    {
        return DepthHistory.written && DepthHistory.written == TemporalAA::SceneFrame ? DepthHistory.Previous() : nullptr;
    }

    // CCoronas::Render, a draw list callback after the fog pass: its effect reads _DEFERRED_GBUFFER_3_, which holds the
    // steady depth while it draws
    static void __cdecl RenderCoronas()
    {
        auto steady = GetSteadyDepth();
        auto depthRT = steady ? rage::grcTextureFactoryPC::GetRTByName("_DEFERRED_GBUFFER_3_") : nullptr;
        IDirect3DTexture9* own = nullptr;
        if (depthRT && depthRT->mD3DTexture)
        {
            own = depthRT->mD3DTexture;
            depthRT->mD3DTexture = steady;
        }
        if (!CoronaRender::Draw())
            shRenderCoronas.unsafe_ccall();
        if (own)
            depthRT->mD3DTexture = own;
    }

    // ---------------------------------------------------------------------------------------------
    // Native DXR, DLAA and FSR

    static inline bool PublishedRT = false;
    static void ClearRayTracing()
    {
        RenderScale::RayTargetMs(false);
        if (Upscaler::SetRayTracingFrame)
            Upscaler::SetRayTracingFrame({}, 0.0f, false, 0.0f);
        if (Upscaler::NotifyRayTracingEvaluated)
            Upscaler::NotifyRayTracingEvaluated(false, TemporalAA::SceneFrame);
        PublishedRT = false;
        ColorHistory.written = 0;
        UpscalerFrame = 0;
    }

    static inline uint32_t UpscalerFrame = 0;             // Last successful helper evaluation
    static inline uint32_t UpscaleTried = 0;              // Last scene submitted to the helper

    // Ctrl+Shift+F8: the upscaler's inputs and output of one frame as DDS files next to the plugin, and the jitter of
    // the frames before it in GTAIV.EFLC.FusionFix.Upscaler.log, to tell what the upscaler was given from what it made
    static inline float RecentJitter[32][2]{};
    static inline uint32_t RecentJitterCount = 0;

    static void DumpUpscalerFrame(const Upscaler::Frame& frame)
    {
        auto save = [](IDirect3DTexture9* texture, const wchar_t* name)
        {
            if (!texture)
                return;
            auto path = FusionLog::PathFor("Upscaler", std::wstring(L".") + name + L".dds");
            auto hr = D3DXSaveTextureToFileW(path.c_str(), D3DXIFF_DDS, texture, nullptr);
            D3DSURFACE_DESC desc{};
            texture->GetLevelDesc(0, &desc);
            FusionLog::Write("Upscaler", "Dump", "%ls: %ux%u format %d, saved 0x%08lX", name, desc.Width, desc.Height,
                int(desc.Format), hr);
        };
        save(frame.Color, L"Color");
        save(frame.Depth, L"Depth");
        save(frame.Motion, L"Motion");
        save(frame.Reactive, L"Reactive");
        save(frame.Output, L"Output");
        FusionLog::Write("Upscaler", "Dump", "render %ux%u, output %ux%u, jitter %.4f %.4f, near %.4f far %.1f fovY %.4f, reset %d, "
            "sharpness %.2f, render scale %.4f", frame.Width, frame.Height, frame.OutputWidth, frame.OutputHeight, frame.JitterX,
            frame.JitterY, frame.CameraNear, frame.CameraFar, frame.CameraFovY, int(frame.Reset || frame.SceneChanged), frame.Sharpness, RenderScale::GetScale());
        auto count = std::min<uint32_t>(RecentJitterCount, 32);
        for (uint32_t i = 0; i < count; ++i)
        {
            auto& j = RecentJitter[(RecentJitterCount - count + i) % 32];
            FusionLog::Write("Upscaler", "Dump", "jitter -%u: %.4f %.4f", count - 1 - i, j[0], j[1]);
        }
    }

    static bool EvaluateHelper(IDirect3DDevice9* device, Upscaler::Backend backend, IDirect3DTexture9* scene, IDirect3DTexture9* output)
    {
        using namespace TemporalAA;

        const bool native = backend == Upscaler::Backend::Native;
        Upscaler::Frame frame;
        frame.Color = scene;
        frame.Depth = DepthRT.Texture();
        frame.Motion = MotionRT.Texture();
        frame.PartialMotion = PartialMotion;
        frame.Output = output;
        frame.Width = static_cast<uint32_t>(HistoryWidth);
        frame.Height = static_cast<uint32_t>(HistoryHeight);
        frame.OutputWidth = native ? frame.Width : RenderScale::GetDisplayWidth();
        frame.OutputHeight = native ? frame.Height : RenderScale::GetDisplayHeight();
        // Dynamic resolution: the inputs are shared at the max render size, this frame at HistoryWidth/Height
        static auto enhanced = FusionFixSettings.GetRef("PREF_UPSCALER_INPUTS");
        frame.MotionRepair = bMotionRepair;
        frame.EnhancedInputs = !native && enhanced && enhanced->get() != 0;
        frame.DynamicResolution = backend == Upscaler::Backend::FSR && RenderScale::IsDynamic();
        frame.MaxWidth = RenderScale::GetMaxRenderWidth();
        frame.MaxHeight = RenderScale::GetMaxRenderHeight();
        frame.JitterX = CurrentCamera.JitterPixels[0];
        frame.JitterY = CurrentCamera.JitterPixels[1];
        frame.CameraNear = CurrentCamera.Near;
        frame.CameraFar = CurrentCamera.Far;
        frame.CameraFovY = CurrentCamera.FovY;
        frame.FrameTimeMs = sceneIntervalMs;
        frame.Sharpness = backend == Upscaler::Backend::FSR ? RenderScale::QualityValue(sharpnessByScale) : 0.0f;
        frame.DLSSPreset = static_cast<uint32_t>(nDLSSPreset);
        frame.Reset = !CanReproject(UpscalerFrame);

        // The camera in world space: rows of the inverse view, which looks along -z
        frame.FrameGeneration = !native && FrameGeneration::IsEnabled();
        static auto neuralRendering = FusionFixSettings.GetRef("PREF_NEURAL_RENDERING");
        frame.NeuralRendering = neuralRendering && neuralRendering->get() != 0;
        frame.NeuralRenderingParams.Intensity = fNeuralRenderingIntensity;
        frame.NeuralRenderingParams.Style = nNeuralRenderingStyle;
        frame.NeuralRenderingParams.LocalStructure = fNeuralRenderingLocalStructure;
        frame.NeuralRenderingParams.LocalTone = fNeuralRenderingLocalTone;
        frame.NeuralRenderingParams.SkinStructure = fNeuralRenderingSkinStructure;
        frame.NeuralRenderingParams.UseAutoMask = bNeuralRenderingAutoMask ? 1u : 0u;
        frame.NeuralRenderingParams.Passes = nNeuralRenderingPasses;
        frame.NeuralRenderingParams.Scale = fNeuralRenderingScale;
        frame.NeuralRenderingParams.HaloGuard = fNeuralRenderingHaloGuard;
        frame.NeuralRenderingParams.Interleave = bNeuralRenderingInterleave ? 1u : 0u;
        frame.HighDynamicRange = HDROutput::IsActive();
        frame.HudLess = frame.FrameGeneration && FrameGeneration::UsesHudLess();
        frame.ResetGeneration = frame.HudLess && HDROutput::BeginCaptureNeedsReset();
        frame.AsyncGeneration = FrameGeneration::UsesAsyncCompute();
        frame.PresentWindow = native ? nullptr : FrameGeneration::HelperPresentWindow();
        frame.AmdPacing = FrameGeneration::UsesAmdPacing();
        const auto& world = CurrentCamera.InverseView;
        const auto& axes = CurrentCamera.Basis.axes;
        for (int i = 0; i < 3; ++i)
        {
            frame.CameraRight[i] = axes[0][i];
            frame.CameraUp[i] = axes[1][i];
            frame.CameraForward[i] = -axes[2][i];
            frame.CameraPosition[i] = static_cast<float>(world.m[3][i]);
        }

        // Feed DXR reflections into the upscaler helper when enabled
        Upscaler::RayTracingTargets rtTargets{};
        const bool wantRt = Upscaler::IsAvailable(Upscaler::Backend::Native) &&
            Upscaler::QueryRayTracingTargets && Upscaler::QueryRayTracingTargets(rtTargets) &&
            rtTargets.Enabled && rtTargets.Normal && rtTargets.Specular;
        static uint32_t previousWater = 0;
        const uint32_t waterModes = wantRt ? rtTargets.WaterFlags : 0;
        if (previousWater != waterModes) frame.Reset = true;
        previousWater = waterModes;
        static uint32_t previousEffects = 0;
        const uint32_t effects = wantRt ? (rtTargets.FeatureFlags | RayTracingSceneProtocol::ReflectionFlags::Enabled) : 0;
        constexpr auto coverage = RayTracingSceneProtocol::ReflectionFlags::ScreenAO | RayTracingSceneProtocol::ReflectionFlags::ScreenGI;
        if ((effects ^ previousEffects) & ~coverage) frame.Reset = true;
        previousEffects = effects;
        // A mode change invalidates both the helper's projection history and
        // the local TAA history before publishing this frame.
        static auto previousMode = Mode::Off;
        const auto mode = GetMode();
        if (mode != previousMode) frame.Reset = true;
        previousMode = mode;
        const BodyMotion* activeCaster = playerBody.primitives ? &playerBody : (playerPed.primitives ? &playerPed : nullptr);
        if (frame.HudLess && !frame.Reset && !PartialMotion && ObjectCaptureFrame == SceneFrame && activeCaster)
        {
            const auto& previous = MotionCamera().ViewProjectionNoJitter;
            const auto& projection = CurrentCamera.ProjectionNoJitter;
            auto ray = CurrentCamera.InverseView * previous;
            RenderScene::PrepareCameraReprojection(ray.m,projection.m,1.0);
            const float casterRadius = activeCaster == &playerBody ? 12.0f : 8.0f;
            frame.Caster = RenderScene::ProjectCaster(ray.m,CurrentCamera.ViewProjectionNoJitter.m,previous.m,
                activeCaster->centre,activeCaster->previous,frame.Width,frame.Height,
                std::abs(projection.m[1][1]) * 0.5 * frame.Height,casterRadius);
        }
        if (wantRt)
        {
            RayTracingSceneProtocol::FrameData rtInput{};
            // Keep the large world translation out of the inverse before converting to float.
            // At distance, cancellation in homogeneous XYZ can move a receiver behind its own wall.
            auto relativeView = CurrentCamera.View;
            for (int axis = 0; axis < 3; ++axis)
            {
                relativeView.m[3][axis] = 0.0;
                rtInput.EyePosition[axis] = frame.CameraPosition[axis];
            }
            TemporalMath::Matrix invVp;
            if (!(relativeView * CurrentCamera.ProjectionNoJitter).TryInverse(invVp))
                return false;
            const auto& previous = MotionCamera();
            // Fold the current eye into the previous projection in double precision.
            auto toWorld = TemporalMath::Matrix::Identity();
            for (int axis = 0; axis < 3; ++axis)
                toWorld.m[3][axis] = world.m[3][axis];
            const auto relativeToPrevious = toWorld * previous.ViewProjectionNoJitter;
            if (!relativeToPrevious.FitsShader()) return false;
            for (int row = 0; row < 4; ++row)
            {
                for (int col = 0; col < 4; ++col)
                {
                    // Transpose from D3D row-vector convention to HLSL column-vector mul(M, v)
                    rtInput.WorldToClip[row][col] = static_cast<float>(CurrentCamera.ViewProjectionNoJitter.m[col][row]);
                    rtInput.ClipToRelativeWorld[row][col] = static_cast<float>(invVp.m[col][row]);
                    rtInput.RelativeWorldToPreviousClip[row][col] = static_cast<float>(relativeToPrevious.m[col][row]);
                }
            }
            RayTracingSceneProtocol::SetRasterOffsets(rtInput, CurrentCamera.JitterPixels, previous.JitterPixels);
            for (int i = 0; i < 3; ++i)
            {
                rtInput.SunDirection[i] = rtTargets.SunDirection[i];
                rtInput.SunColor[i] = rtTargets.SunColor[i];
                rtInput.SkyZenithColor[i] = rtTargets.SkyZenithColor[i];
                rtInput.SkyHorizonColor[i] = rtTargets.SkyHorizonColor[i];
                rtInput.AmbientColor[i] = rtTargets.AmbientColor[i];
                rtInput.Fx.AmbientWeights()[i] = rtTargets.AmbientWeights[i];
            }
            rtInput.SunIntensity = rtTargets.SunIntensity;
            rtInput.Fx.Paint = rtTargets.Paint;
            rtInput.AmbientScale = 1.0f;
            rtInput.ScreenGIRange = rtTargets.ScreenGIRange;
            rtInput.ScreenGIRayLength = rtTargets.ScreenGIRayLength;
            rtInput.GlossCutoff = rtTargets.GlossCutoff;
            rtInput.Wetness = rtTargets.Wetness;
            rtInput.GlassRoughness = rtTargets.GlassRoughness;
            rtInput.FullRoughness = rtTargets.FullRoughness;
            rtInput.NearClip = CurrentCamera.Near;
            rtInput.FarClip = CurrentCamera.Far;
            rtInput.FrameIndex = SceneFrame;
            rtInput.Fx.Debug = Upscaler::RayReflectionView.load();
            rtInput.MaxRayDistance = (std::min)(rtTargets.SceneRadius, 200.0f);
            rtInput.Flags = RayTracingSceneProtocol::ReflectionFlags::Enabled | rtTargets.FeatureFlags;
            rtInput.TargetMs = RenderScale::RayTargetMs(
                (rtInput.Flags & RayTracingSceneProtocol::ReflectionFlags::Budget) != 0, rtInput.Fx.Debug != 0);
            rtInput.EffectPressure = RenderScale::EffectPressure();
            RayTracingSceneProtocol::SetVolumeFog(rtInput, rtTargets.SceneFogDensity, rtTargets.AerialExtinction, rtTargets.VolumeLightBoost);
            frame.RtFeatures = rtTargets.RequestedFeatures;
            frame.RtWaterModes = rtTargets.WaterFlags;
            D3DSURFACE_DESC water{};
            if (rtTargets.Water && SUCCEEDED(rtTargets.Water->GetLevelDesc(0, &water)) &&
                water.Width == frame.Width && water.Height == frame.Height && water.Format == D3DFMT_A16B16G16R16F)
                frame.RtWater = rtTargets.Water;
            rtInput.Water = rtTargets.WaterFlags;
            rtInput.WaterIntensity = rtTargets.WaterIntensity;
            rtInput.Fx.WaterWind[2] = rtTargets.WaterWind;
            rtInput.WaterTimeMs = CTimer::m_snTimeInMilliseconds ? *CTimer::m_snTimeInMilliseconds : 0u;
            rtInput.CloudCover = rtTargets.CloudCover;
            // CPU fallback from CClock / CWeather when RAGE 3D passes are skipped or haven't populated sky/sun constants.
            {
                const float sunLen2 = rtInput.SunDirection[0] * rtInput.SunDirection[0] +
                    rtInput.SunDirection[1] * rtInput.SunDirection[1] +
                    rtInput.SunDirection[2] * rtInput.SunDirection[2];
                const float skySum = rtInput.SkyZenithColor[0] + rtInput.SkyZenithColor[1] + rtInput.SkyZenithColor[2] +
                    rtInput.SkyHorizonColor[0] + rtInput.SkyHorizonColor[1] + rtInput.SkyHorizonColor[2];
                const float hour = (CClock::ms_nGameClockHours && CClock::ms_nGameClockMinutes)
                    ? float(CClock::GetHours()) + float(CClock::GetMinutes()) / 60.0f
                    : 12.0f;
                const float rainNow = CWeather::Rain ? std::clamp(*CWeather::Rain, 0.0f, 1.0f) : 0.0f;
                // Ground wetness follows evaporation after precipitation stops.
                // Match WetGround's full-rain reference for airborne effects.
                rtInput.Fx.Rain[3] = CWeather::Rain && std::isfinite(rainNow) ?
                    std::clamp(rainNow / 0.7f,0.f,1.f) : std::clamp(rtInput.Wetness,0.f,1.f);
                if (rtInput.Wetness <= 0.001f && rainNow > 0.01f)
                    rtInput.Wetness = rainNow;
                if (rtInput.CloudCover <= 0.001f)
                {
                    const auto cloudCover = [](CWeather::eWeatherType w)
                    {
                        switch (w)
                        {
                            case CWeather::EXTRASUNNY:  return 0.08f;
                            case CWeather::SUNNY:       return 0.22f;
                            case CWeather::SUNNY_WINDY: return 0.30f;
                            case CWeather::CLOUDY:      return 0.72f;
                            case CWeather::RAIN:        return 0.90f;
                            case CWeather::DRIZZLE:     return 0.80f;
                            case CWeather::FOGGY:       return 0.65f;
                            case CWeather::LIGHTNING:   return 0.96f;
                            default:                    return 0.25f;
                        }
                    };
                    rtInput.CloudCover = 0.25f;
                    if (CWeather::OldWeatherType && CWeather::NewWeatherType && CWeather::InterpolationValue)
                    {
                        const float c0 = cloudCover(*CWeather::OldWeatherType);
                        const float c1 = cloudCover(*CWeather::NewWeatherType);
                        const float t = std::clamp(*CWeather::InterpolationValue, 0.0f, 1.0f);
                        rtInput.CloudCover = c0 + (c1 - c0) * t;
                    }
                }
                if (sunLen2 < 0.01f)
                {
                    const float angle = (hour - 6.0f) * (3.14159265f / 12.0f);
                    const float elev = std::sin(angle);
                    const float horiz = std::cos(angle);
                    const float dirZ = elev >= -0.05f ? (std::max)(elev, 0.04f) : (std::max)(-elev * 0.55f, 0.15f);
                    const float dirX = horiz * 0.82f;
                    const float dirY = -0.57f * std::abs(horiz) - 0.15f;
                    const float invLen = 1.0f / std::sqrt(dirX * dirX + dirY * dirY + dirZ * dirZ);
                    rtInput.SunDirection[0] = dirX * invLen;
                    rtInput.SunDirection[1] = dirY * invLen;
                    rtInput.SunDirection[2] = dirZ * invLen;
                }
                if (skySum < 0.001f)
                {
                    const float day = std::clamp(std::sin((hour - 6.0f) * (3.14159265f / 12.0f)), 0.0f, 1.0f);
                    const float dusk = std::exp(-std::pow((day - 0.12f) / 0.18f, 2.0f));
                    const float clear = 1.0f - 0.65f * rtInput.CloudCover;
                    rtInput.SkyZenithColor[0] = 0.015f + (0.14f + 0.12f * dusk) * day * clear + 0.08f * day * rtInput.CloudCover;
                    rtInput.SkyZenithColor[1] = 0.022f + (0.30f + 0.04f * dusk) * day * clear + 0.09f * day * rtInput.CloudCover;
                    rtInput.SkyZenithColor[2] = 0.055f + 0.62f * day * clear + 0.11f * day * rtInput.CloudCover;
                    rtInput.SkyHorizonColor[0] = 0.03f + (0.42f + 0.35f * dusk) * day;
                    rtInput.SkyHorizonColor[1] = 0.04f + (0.50f + 0.12f * dusk) * day;
                    rtInput.SkyHorizonColor[2] = 0.08f + (0.62f - 0.15f * dusk) * day;
                    rtInput.AmbientColor[0] = 0.03f + 0.22f * day;
                    rtInput.AmbientColor[1] = 0.04f + 0.25f * day;
                    rtInput.AmbientColor[2] = 0.07f + 0.30f * day;
                    rtInput.SunColor[0] = day > 0.02f ? (1.0f + 0.2f * dusk) : 0.35f;
                    rtInput.SunColor[1] = day > 0.02f ? (0.92f - 0.25f * dusk) : 0.45f;
                    rtInput.SunColor[2] = day > 0.02f ? (0.80f - 0.45f * dusk) : 0.72f;
                    rtInput.SunIntensity = day > 0.02f ? (0.3f + 2.4f * day) * clear : 0.12f;
                }
            }
            rtInput.InteriorFactor = TimeCycle::m_InteriorBlendStrength
                ? std::clamp(*TimeCycle::m_InteriorBlendStrength, 0.0f, 1.0f) : 0.0f;
            const auto tcGrade = TimeCycle::SampleGrading ? TimeCycle::SampleGrading() : TimeCycle::Grading{};
            if (CCutsceneManager::IsRunning())
            {
                rtInput.DofFocus = tcGrade.valid && tcGrade.dofStart > 0.5f ? tcGrade.dofStart : 4.5f;
                rtInput.DofStrength = tcGrade.valid && tcGrade.dofBlur > 0.01f ? std::clamp(tcGrade.dofBlur, 0.15f, 0.75f) : 0.55f;
            }
            else if (tcGrade.valid && tcGrade.dofStart > 1.0f && tcGrade.dofBlur > 0.02f)
            {
                rtInput.DofFocus = tcGrade.dofStart;
                rtInput.DofStrength = std::clamp(tcGrade.dofBlur * 0.45f, 0.0f, 0.35f);
            }
            rtInput.PostFxGrade[0] = tcGrade.valid ? tcGrade.desaturation : 0.0f;
            rtInput.PostFxGrade[1] = tcGrade.valid ? tcGrade.contrast : 1.0f;
            rtInput.PostFxGrade[2] = tcGrade.valid ? tcGrade.bloomScale : 0.14f;
            rtInput.PostFxGrade[3] = (CCamera::isScreenFadedOut && CCamera::isScreenFadedOut()) ? 1.0f : 0.0f;
            rtInput.PostFxScreen[0] = tcGrade.valid ? tcGrade.colorTint[0] : 1.0f;
            rtInput.PostFxScreen[1] = tcGrade.valid ? tcGrade.colorTint[1] : 1.0f;
            rtInput.PostFxScreen[2] = tcGrade.valid ? tcGrade.colorTint[2] : 1.0f;
            if ((rtInput.Flags & RayTracingSceneProtocol::ReflectionFlags::Fog) && rtTargets.BuildFogCloud)
                rtTargets.BuildFogCloud(rtInput);
            rtInput.ScreenGIIntensity = rtTargets.ScreenGIIntensity;
            if (frame.EnhancedInputs)
                rtInput.Flags |= RayTracingSceneProtocol::ReflectionFlags::EnhancedInputs;
            if (rtTargets.FastChecker)
                rtInput.Flags |= RayTracingSceneProtocol::ReflectionFlags::FastChecker;
            if (rtTargets.Ssr)
                rtInput.Flags |= RayTracingSceneProtocol::ReflectionFlags::HasSsrMask;
            if (rtTargets.GlassReflection)
                rtInput.Flags |= RayTracingSceneProtocol::ReflectionFlags::Storefronts;
            // Only secondary hits sample the pre-fog scene. A rejected
            // water guide must not trigger extra full-resolution copies.
            const auto guides = RenderScene::ScreenGuides::Required(rtTargets.FeatureFlags,
                frame.RtWater ? rtTargets.WaterFlags : 0u,rtTargets.WaterIntensity);
            D3DSURFACE_DESC material{};
            // Paint-specific lighting reuse and environment validation also need the receiver category.
            if (guides.material && rtTargets.MaterialId &&
                SUCCEEDED(rtTargets.MaterialId->GetLevelDesc(0, &material)) && material.Format == D3DFMT_R16F &&
                material.Width == frame.Width && material.Height == frame.Height)
                frame.RtMaterial = rtTargets.MaterialId;
            D3DSURFACE_DESC diffuse{};
            if (guides.diffuse && rtTargets.Diffuse && SUCCEEDED(rtTargets.Diffuse->GetLevelDesc(0, &diffuse)) &&
                diffuse.Width == frame.Width && diffuse.Height == frame.Height && diffuse.Format == D3DFMT_A8R8G8B8)
            {
                rtInput.Flags |= RayTracingSceneProtocol::ReflectionFlags::HasDiffuse;
                frame.RtDiffuse = rtTargets.Diffuse;
            }
            D3DSURFACE_DESC glassScene{};
            if (guides.preFog && rtTargets.GlassSceneColor && SUCCEEDED(rtTargets.GlassSceneColor->GetLevelDesc(0, &glassScene)) &&
                glassScene.Width == frame.Width && glassScene.Height == frame.Height &&
                glassScene.Format == D3DFMT_A16B16G16R16F)
            {
                rtInput.Flags |= RayTracingSceneProtocol::ReflectionFlags::HasGlassSceneColor;
                frame.RtGlassSceneColor = rtTargets.GlassSceneColor;
            }
            if (!frame.Reset)
                rtInput.Flags |= RayTracingSceneProtocol::ReflectionFlags::HistoryValid;
            else
                rtInput.Flags |= RayTracingSceneProtocol::ReflectionFlags::ResetCache;
            if (Upscaler::SetRayTracingFrame)
            {
                Upscaler::SetRayTracingFrame(rtInput, rtTargets.SceneRadius, frame.RtWater != nullptr, rtTargets.WaterLevel);
                PublishedRT = true;
            }

            frame.RtNormal = rtTargets.Normal;
            frame.RtSpecular = rtTargets.Specular;
            frame.RtReflection = rtTargets.Reflection;
            frame.CopyReflections = (rtInput.Flags & RayTracingSceneProtocol::ReflectionFlags::Reflections) != 0;
            frame.RtChangesColor = (rtInput.Flags & RayTracingSceneProtocol::ReflectionFlags::Lighting) || (rtInput.Water && frame.RtWater);
            frame.RtGlassReflection = rtTargets.GlassReflection;
            frame.RtSsr = rtTargets.Ssr;
            frame.RtEnvironment = rtTargets.Environment;
            frame.EnvironmentFrame = rtTargets.EnvironmentFrame;
            std::memcpy(frame.EnvironmentView, rtTargets.EnvironmentView, sizeof(frame.EnvironmentView));
        }
        else
        {
            if (PublishedRT) ClearRayTracing();
            if (native) return false;
        }

        if (Upscaler::Profile)
            Upscaler::Profile(device, Upscaler::ProfilePart::Reactive, true);
        frame.Reactive = (backend != Upscaler::Backend::DLSS || wantRt) ?
            RenderReactive(device, scene) : nullptr;
        if (Upscaler::Profile)
            Upscaler::Profile(device, Upscaler::ProfilePart::Reactive, false);
        if (frame.HudLess) frame.HudLess = FrameGeneration::BeforeEvaluate();
        if (Upscaler::Profile)
            Upscaler::Profile(device, Upscaler::ProfilePart::Upscale, true);
        bool evaluated = Upscaler::Evaluate(backend, frame);
        if (Upscaler::Profile)
            Upscaler::Profile(device, Upscaler::ProfilePart::Upscale, false);
        if (frame.HudLess) FrameGeneration::AfterEvaluate(evaluated);
        if (wantRt && Upscaler::NotifyRayTracingEvaluated)
            Upscaler::NotifyRayTracingEvaluated(evaluated, SceneFrame);
        // Preserve a reset detected while publishing the scene, even if
        // the helper fails and this frame falls back to local TAA.
        if (frame.SceneChanged || (evaluated && native && frame.Reset)) ColorHistory.written = 0;
        if (!evaluated)
            return false;

        RecentJitter[RecentJitterCount % 32][0] = frame.JitterX;
        RecentJitter[RecentJitterCount % 32][1] = frame.JitterY;
        ++RecentJitterCount;
        static bool dumpKeyDown = false;
        bool down = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_SHIFT) & 0x8000) && (GetAsyncKeyState(VK_F8) & 0x8000);
        if (down && !dumpKeyDown)
            DumpUpscalerFrame(frame);
        dumpKeyDown = down;

        UpscalerFrame = SceneFrame;
        return true;
    }

    // The size of the scene's viewport (the output size with a render scale), for RemoveJitterAfterResolve
    static inline int32_t SceneViewportWidth = 0;
    static inline int32_t SceneViewportHeight = 0;

public:
    // Rebuilds the composite matrices of a viewport and uploads them when it's the current one
    static inline void(__fastcall* RegenerateMatrices)(rage::grcViewport*, void*) = nullptr;

    // CRenderPhaseDrawScene keeps drawing after the post processing, into the resolved image and with the viewport
    // of the scene: CoronasCB (time cycle, ped impostors), render list 10, Coronas::Render, 3D markers. Nothing
    // resolves them, so the jitter would show as it is: they get the projection without it.
    static void RemoveJitterAfterResolve()
    {
        if (!RegenerateMatrices || !TemporalAA::IsSceneResolved())
            return;
        auto viewport = rage::GetCurrentViewport();
        if (!viewport || !viewport->mIsPerspective || viewport->mWidth != SceneViewportWidth || viewport->mHeight != SceneViewportHeight)
            return;
        // P[2][0] and P[2][1] are the projection offsets without jitter, see SetCameraPerspective
        if (viewport->mProjectionMatrix[2][0] == viewport->field_2D8 && viewport->mProjectionMatrix[2][1] == viewport->field_2DC)
            return;
        viewport->mProjectionMatrix[2][0] = viewport->field_2D8;
        viewport->mProjectionMatrix[2][1] = viewport->field_2DC;
        RegenerateMatrices(viewport, nullptr);
    }

    // ---------------------------------------------------------------------------------------------
    // Resolve the HDR scene before bloom. Success publishes the output for this frame.
    // On failure PostFX can retry local TAA with a separate target.

    static bool Resolve(IDirect3DDevice9* device, IDirect3DTexture9* scene, IDirect3DTexture9* outputTexture, IDirect3DSurface9* output)
    {
        using namespace TemporalAA;

        if (!scene || !output || !CurrentCamera.Valid || !GetMotionVectors() || !DepthRT.Current())
            return false;

        // A late retry can run local TAA but must not submit the helper twice.
        auto mode = GetMode();
        if ((mode == Mode::DLAA || mode == Mode::FSR) && UpscaleTried != SceneFrame)
        {
            UpscaleTried = SceneFrame;
            auto backend = mode == Mode::DLAA ? Upscaler::Backend::DLSS : Upscaler::Backend::FSR;
            if (outputTexture && EvaluateHelper(device, backend, scene, outputTexture))
            {
                // The TAA history did not follow these frames
                ColorHistory.written = 0;
                ResolveFrame = SceneFrame;
                ResolvePresent = PresentFrame.load();
                return true;
            }
        }
        if (NativeRayTracing && (mode == Mode::Off || mode == Mode::TAA) && UpscaleTried != SceneFrame)
        {
            // TAA consumes the lit scene and writes its own output and history.
            UpscaleTried = SceneFrame;
            auto destination = mode == Mode::TAA ? scene : outputTexture;
            const bool previouslyLit = UpscalerFrame != 0 && UpscalerFrame + 1 == SceneFrame;
            const bool ready = destination && EvaluateHelper(device, Upscaler::Backend::Native, scene, destination);
            if (!ready)
            {
                if (previouslyLit) ColorHistory.written = 0;
                UpscalerFrame = 0;
            }
            if (mode == Mode::Off)
            {
                ColorHistory.written = 0;
                if (ready) ResolveFrame = SceneFrame;
                return ready;
            }
        }
        else if (UpscalerFrame != SceneFrame)
            UpscalerFrame = 0;
        if (mode == Mode::Off) return false;

        // Local TAA only runs at native size. When the scene is also the destination,
        // render once into history and publish that unmodified image before adding rain.
        const bool inPlace = outputTexture == scene;
        auto* shader = inPlace ? ResolveInPlacePS : ResolvePS;
        if (!shader || RenderScale::IsActive() ||
            !ColorHistory.Ensure(device, HistoryWidth, HistoryHeight, D3DFMT_A16B16G16R16F))
            return false;

        const bool historyValid = fCurrentWeightMin < 1.0f && CanReproject(ColorHistory.written);

        auto width = static_cast<float>(HistoryWidth);
        auto height = static_cast<float>(HistoryHeight);
        const bool reactive = historyValid && IsOpaqueReady() &&
            RenderScene::TemporalMaskCanRaiseWeight(fCurrentWeightMin, fReactiveScale, fReactiveMax);
        float constants[7 * 4] =
        {
            1.0f / width, 1.0f / height, width, height,
            0.0f, 0.0f, historyValid ? 1.0f : 0.0f, fVarianceClipGamma,
            fCurrentWeightMin, fCurrentWeightMax, fCurrentWeightPerPixel, fLumaWeight,
            fReactiveScale, fReactiveMax, reactive ? 1.0f : 0.0f, 0.0f,
        };

        // Pack the separable Gaussian as one row per register (c4-c6).
        const auto horizontal = RenderScene::TemporalWeights(CurrentCamera.JitterPixels[0]);
        const auto vertical = RenderScene::TemporalWeights(CurrentCamera.JitterPixels[1]);
        for (int y = 0; y < 3; ++y)
            for (int x = 0; x < 3; ++x)
                constants[16 + y * 4 + x] = horizontal[x] * vertical[y];

        auto* next = ColorHistory.Next();
        const bool drawn = RunFullscreen(device, { inPlace ? next : output, shader, width, height, constants, 7, inPlace ? nullptr : next },
            {
                { 0, scene },
                { 1, ColorHistory.Previous(), D3DTEXF_LINEAR },
                { 2, MotionRT.Texture() },
                { 3, DepthRT.Texture() },
                { 4, reactive ? OpaqueRT.Texture() : nullptr },
            });
        if (!drawn) return false;
        if (inPlace)
        {
            auto* runtime = RageDirect3DDevice9::RealDevice(device);
            if (FAILED(runtime->StretchRect(next, nullptr, output, nullptr, D3DTEXF_NONE))) return false;
        }

        ColorHistory.Commit();
        ResolveFrame = SceneFrame;
        ResolvePresent = PresentFrame.load();
        return true;
    }

    static bool IsCameraCut()
    {
        using namespace TemporalAA;

        if (!PreviousCamera.Valid || PreviousCamera.Frame + 1 != CurrentCamera.Frame)
            return true;

        const auto& currentInverse = CurrentCamera.InverseView;
        const auto& previousInverse = PreviousCamera.InverseView;
        auto dx = currentInverse.m[3][0] - previousInverse.m[3][0];
        auto dy = currentInverse.m[3][1] - previousInverse.m[3][1];
        auto dz = currentInverse.m[3][2] - previousInverse.m[3][2];
        if (dx * dx + dy * dy + dz * dz > fCameraCutDistance * fCameraCutDistance)
            return true;

        return CurrentCamera.Basis.RotationCut(PreviousCamera.Basis);
    }

    // At startup and on Ctrl+Shift+F10 (IniReload): each of these is looked at every frame; the ones that decide which
    // targets are made are read at startup alone.
    static void ReadSettings(CIniReader& iniReader)
    {
        nJitterPhases = std::clamp(iniReader.ReadInteger("ANTIALIASING", "JitterPhases", 8), 2, 128);
        fCurrentWeightMin = std::clamp(IniReload::ReadFinite(iniReader, "ANTIALIASING", "CurrentFrameWeightMin", 0.08f), 0.01f, 1.0f);
        fCurrentWeightMax = std::clamp(IniReload::ReadFinite(iniReader, "ANTIALIASING", "CurrentFrameWeightMax", 0.2f), fCurrentWeightMin, 1.0f);
        fCurrentWeightPerPixel = std::max(IniReload::ReadFinite(iniReader, "ANTIALIASING", "CurrentFrameWeightPerPixelOfMotion", 0.1f), 0.0f);
        fVarianceClipGamma = std::clamp(IniReload::ReadFinite(iniReader, "ANTIALIASING", "VarianceClipGamma", 1.25f), 0.5f, 4.0f);
        fLumaWeight = std::clamp(IniReload::ReadFinite(iniReader, "ANTIALIASING", "LumaWeight", 1.0f), 0.0f, 16.0f);
        fObjectDepthBias = std::clamp(IniReload::ReadFinite(iniReader, "ANTIALIASING", "ObjectDepthBias", 0.00002f), 0.0f, 0.01f);
        fNeuralRenderingIntensity = std::clamp(IniReload::ReadFinite(iniReader, "ANTIALIASING", "NeuralRenderingIntensity", 0.85f), 0.0f, 1.0f);
        nNeuralRenderingStyle = std::clamp(iniReader.ReadInteger("ANTIALIASING", "NeuralRenderingStyle", 0), 0, 2);
        fNeuralRenderingLocalStructure = std::clamp(IniReload::ReadFinite(iniReader, "ANTIALIASING", "NeuralRenderingLocalStructure", 1.15f), 0.0f, 2.0f);
        fNeuralRenderingLocalTone = std::clamp(IniReload::ReadFinite(iniReader, "ANTIALIASING", "NeuralRenderingLocalTone", 1.1f), 0.0f, 2.0f);
        fNeuralRenderingSkinStructure = std::clamp(IniReload::ReadFinite(iniReader, "ANTIALIASING", "NeuralRenderingSkinStructure", 0.45f), -1.0f, 2.0f);
        bNeuralRenderingAutoMask = iniReader.ReadInteger("ANTIALIASING", "NeuralRenderingAutoMask", 1) != 0;
        nNeuralRenderingPasses = static_cast<uint32_t>(std::clamp(iniReader.ReadInteger("ANTIALIASING", "NeuralRenderingPasses", 1), 1, 4));
        fNeuralRenderingScale = std::clamp(IniReload::ReadFinite(iniReader, "ANTIALIASING", "NeuralRenderingScale", 1.0f), 0.5f, 1.0f);
        fNeuralRenderingHaloGuard = std::clamp(IniReload::ReadFinite(iniReader, "ANTIALIASING", "NeuralRenderingHaloGuard", 0.0f), 0.0f, 1.0f);
        bNeuralRenderingInterleave = iniReader.ReadInteger("ANTIALIASING", "NeuralRenderingInterleave", 0) != 0;
        bMotionRepair = iniReader.ReadInteger("ANTIALIASING", "MotionRepair", 0) != 0;
        bObjectMotionVectors = iniReader.ReadInteger("ANTIALIASING", "ObjectMotionVectors", 1) != 0;
        fCameraCutDistance = std::max(IniReload::ReadFinite(iniReader, "ANTIALIASING", "CameraCutDistance", 25.0f), 1.0f);
        nDLSSPreset = std::clamp(iniReader.ReadInteger("ANTIALIASING", "DLSSPreset", 0), 0, 15);
        const float defaultSharpness = std::clamp(IniReload::ReadFinite(iniReader, "ANTIALIASING", "FSRSharpness", 0.0f), 0.0f, 1.0f);
        const char* names[] = { "FSRSharpnessQuality", "FSRSharpnessBalanced", "FSRSharpnessPerformance" };
        for (size_t i = 0; i < std::size(names); ++i)
        {
            const float value = IniReload::ReadFinite(iniReader, "ANTIALIASING", names[i], -1.0f);
            sharpnessByScale[i] = value < 0.0f ? defaultSharpness : std::clamp(value, 0.0f, 1.0f);
        }
        fReactiveScale = std::clamp(IniReload::ReadFinite(iniReader, "ANTIALIASING", "ReactiveMaskScale", 2.0f), 0.0f, 64.0f);
        fReactiveMax = std::clamp(IniReload::ReadFinite(iniReader, "ANTIALIASING", "ReactiveMaskMaximum", 0.75f), 0.0f, 1.0f);
        bRainLayer = iniReader.ReadInteger("ANTIALIASING", "RainAfterAntialiasing", 1) != 0;
    }

    Temporal()
    {
        FusionFix::onInitEventAsync() += []()
        {
            CIniReader iniReader("");
            // These size the targets (CreateResources): read at startup only
            bSkinnedMotionVectors = iniReader.ReadInteger("ANTIALIASING", "SkinnedMotionVectors", 1) != 0;
            bReactiveMask = iniReader.ReadInteger("ANTIALIASING", "ReactiveMask", 1) != 0;
            bSteadyDepth = iniReader.ReadInteger("ANTIALIASING", "SteadyDepth", 1) != 0;
            ReadSettings(iniReader);
            IniReload::Add(ReadSettings);

            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&Resolve, &hm);

            // Rebuilds the composite matrices of a viewport (RemoveJitterAfterResolve)
            auto pattern = find_pattern("55 8B EC 83 E4 F8 51 56 8B F1 8D 86 80 00 00 00 50 8D 86 80 01 00 00 50 8D 8E C0 00 00 00 E8",
                "56 8B F1 8D 86 80 00 00 00 50 8D 86 80 01 00 00 50 8D 8E C0 00 00 00 E8");
            if (!pattern.empty())
                RegenerateMatrices = reinterpret_cast<decltype(RegenerateMatrices)>(pattern.get_first(0));

            // Main camera perspective, CCamFinal
            pattern = hook::pattern("F3 0F 11 04 24 53 E8 ? ? ? ? 5F 5E 5B 8B E5");
            if (!pattern.empty())
                hbSetCameraPerspective.fun = injector::MakeCALL(pattern.get_first(6), SetCameraPerspective, true).get();
            else
            {
                pattern = hook::pattern("B9 ? ? ? ? D9 47 54 D9 5C 24 08 D9 44 24 ? D9 5C 24 04 D9 47 50 D9 1C 24 56 E8");
                if (!pattern.empty())
                    hbSetCameraPerspective.fun = injector::MakeCALL(pattern.get_first(27), SetCameraPerspective, true).get();
            }

            // Entity AddToDrawList implementations (vtable slot 35): CPed, CVehicle, CObject, CCutsceneObject, CPhysical
            pattern = find_pattern("83 EC 14 53 55 8B 6C 24 20 8B D9", "83 EC 14 55 8B 6C 24 1C 83 FD 01");
            if (!pattern.empty())
                AddToDrawListHook<0>::hook = safetyhook::create_inline(pattern.get_first(0), AddToDrawListHook<0>::AddToDrawList);

            pattern = find_pattern("83 EC 44 A1 ? ? ? ? 33 C4 89 44 24 40 8A 44 24 50", "83 EC 30 53 8B 5C 24 3C 56 8B F1");
            if (!pattern.empty())
                AddToDrawListHook<1>::hook = safetyhook::create_inline(pattern.get_first(0), AddToDrawListHook<1>::AddToDrawList);

            pattern = find_pattern("83 EC 08 56 8B F1 F7 86 10 02 00 00 00 00 10 00", "51 56 8B F1 F7 86 10 02 00 00 00 00 10 00");
            if (!pattern.empty())
                AddToDrawListHook<2>::hook = safetyhook::create_inline(pattern.get_first(0), AddToDrawListHook<2>::AddToDrawList);

            pattern = find_pattern("53 8B D9 8B 83 14 03 00 00", "56 8B F1 8B 86 14 03 00 00");
            if (!pattern.empty())
                AddToDrawListHook<3>::hook = safetyhook::create_inline(pattern.get_first(0), AddToDrawListHook<3>::AddToDrawList);

            pattern = hook::pattern("51 56 8B F1 83 7E 34 00");
            if (!pattern.empty())
                AddToDrawListHook<4>::hook = safetyhook::create_inline(pattern.get_first(0), AddToDrawListHook<4>::AddToDrawList);

            // CRain::Render, called by the visual effects' draw list callback
            pattern = hook::pattern("55 8B EC 83 E4 F0 83 EC 6C B9 ? ? ? ? 56 FF 35");
            if (!pattern.empty())
                shRenderRain = safetyhook::create_inline(pattern.get_first(0), RenderRain);

            // CCoronas::Render, called by its draw list callback
            pattern = hook::pattern("53 8B DC 83 EC 08 83 E4 F0 83 C4 04 55 8B 6B 04 89 6C 24 04 8B EC 81 EC ? ? ? ? A1 ? ? ? ? 33 C5 89 45 FC 56 57 E8");
            if (!pattern.empty())
                shRenderCoronas = safetyhook::create_inline(pattern.get_first(0), RenderCoronas);

            FusionFixSettings.SetAvailability("PREF_ANTIALIASING", [](int32_t value) -> bool
            {
                switch (value)
                {
                case FusionFixSettings.AntialiasingText.eTAA:
                    // resolved by Fusion Fix post processing
                    return GetD3DX9_43DLL() != nullptr;
                // While the helper starts they count as there, as for the render scale: moved to TAA meanwhile, the
                // scale was decided at 1.0 and put right with a device reset in the menu once the helper answered,
                // which made the next loading much longer
                case FusionFixSettings.AntialiasingText.eDLAA:
                    return Upscaler::MayBeAvailable(Upscaler::Backend::DLSS);
                case FusionFixSettings.AntialiasingText.eFSR:
                    return Upscaler::MayBeAvailable(Upscaler::Backend::FSR);
                default:
                    return true;
                }
            });
            FusionFixSettings.RefreshAvailability("PREF_ANTIALIASING");

            // DLAA and FSR become available once the helper has started, a saved choice comes back then. The first
            // call comes after the device was created, when it's known whether SMAA can run.
            static auto refreshAvailability = []()
            {
                static uint32_t generation = UINT32_MAX;
                if (generation != Upscaler::Generation())
                {
                    generation = Upscaler::Generation();
                    FusionFixSettings.RefreshAvailability("PREF_ANTIALIASING");
                }
            };
            FusionFix::onGameProcessEvent() += []() { refreshAvailability(); };
            FusionFix::onMenuDrawingEvent() += []() { refreshAvailability(); };

            FusionFix::onShutdownEvent() += []()
            {
                Upscaler::Shutdown();
            };

            FusionFix::onAfterEndScene() += []()
            {
                ++PresentFrame;
                // The main menu draws no scene: without this the helper started, and DLAA and FSR became
                // available, only once the world was loaded
                Upscaler::Update();
            };

            FusionFix::onBeforeReset() += []()
            {
                DrawCapture::InvalidateShaderIdentities();
                ReleaseSceneTargets();
            };

            CRenderPhaseDeferredLighting_SceneToGBuffer::OnBuildRenderList() += []()
            {
                bBuildingSceneList = IsCameraScene();
                if (bBuildingSceneList)
                {
                    BuildingPlayerCar = markPlayerVehicle.load(std::memory_order_relaxed) && CPlayer::findPlayerCar ?
                        CPlayer::findPlayerCar() : 0;
                    Append(CTemporalDC::Type::SceneBegin);
                }
            };

            CRenderPhaseDeferredLighting_SceneToGBuffer::OnAfterBuildRenderList() += []()
            {
                if (bBuildingSceneList)
                {
                    if (TemporalAA::AppendBeforeSceneEnd)
                        TemporalAA::AppendBeforeSceneEnd();
                    Append(CTemporalDC::Type::SceneEnd);
                }
                bBuildingSceneList = false;
            };
        };
    }
} Temporal;

namespace TemporalDraws
{
    // A draw's world matrix as CEntity holds one (right, forward, up, position rows). The registers hold it either as it
    // is or transposed: the translation is in the last row or column. A skinned draw (a car's body) has only its
    // position there, the rotation is its bones': the first, the root (a car's chassis), turns it, its registers
    // holding the columns of a 4x3, x y z of each axis and of an offset added to the position
    inline bool DrawMatrix(const Temporal::DrawRecord& draw, float m[16])
    {
        const float* w = draw.World;
        const bool rows = std::abs(w[12]) + std::abs(w[13]) + std::abs(w[14]) >= std::abs(w[3]) + std::abs(w[7]) + std::abs(w[11]);
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 4; ++c)
                m[r * 4 + c] = rows ? w[r * 4 + c] : w[c * 4 + r];
        if (draw.Bones >= 0 && size_t(draw.Bones) + 12 <= Temporal::BonesPrevious.size())
        {
            const float* b = &Temporal::BonesPrevious[draw.Bones];
            for (int axis = 0; axis < 4; ++axis)
                for (int k = 0; k < 3; ++k)
                    m[axis * 4 + k] = axis < 3 ? b[k * 4 + axis] : m[12 + k] + b[k * 4 + 3];
        }
        return std::isfinite(m[12]) && std::isfinite(m[13]) && std::isfinite(m[14]);
    }
}

export namespace TemporalAA
{
    bool IsTemporalAntialiasing(int32_t value)
    {
        return value == FusionFixSettings.AntialiasingText.eTAA || value == FusionFixSettings.AntialiasingText.eDLAA || value == FusionFixSettings.AntialiasingText.eFSR;
    }

    Mode GetMode()
    {
        static auto aa = FusionFixSettings.GetRef("PREF_ANTIALIASING");
        if (!aa)
            return Mode::Off;
        switch (aa->get())
        {
        case FusionFixSettings.AntialiasingText.eTAA:
            return Mode::TAA;
        case FusionFixSettings.AntialiasingText.eDLAA:
            return Upscaler::IsAvailable(Upscaler::Backend::DLSS) ? Mode::DLAA : Mode::TAA;
        case FusionFixSettings.AntialiasingText.eFSR:
            return Upscaler::IsAvailable(Upscaler::Backend::FSR) ? Mode::FSR : Mode::TAA;
        default:
            return Mode::Off;
        }
    }

    float ObjectDepthBias()
    {
        return Temporal::fObjectDepthBias;
    }

    // Render thread, after the G-buffer pass: the world matrix this frame's G-buffer drew the entity with, in CEntity's
    // layout (right, forward, up, position rows). Of its draws, the one standing nearest `around` (the entity's position
    // as known), within `reach` metres. False when object motion vectors are off or the entity was not drawn.
    // drawCount and nearest, where given: how many draws the entity had (-1 none recorded) and how far the nearest
    // draw's matrix stood from around, for the box shadows' log
    // heading, where given (x, y of the forward expected): only draws facing within about 25 degrees of it count, the
    // car's own parts drawn with its rotation (a skinned body may carry none of its own; wheels turn and doors swing)
    // skinned, where given: whether the draw taken was skinned, its matrix the entity's own (a car's body by its chassis)
    // bodyReach: how far a skinned draw may stand from around. All the draws are the entity's own, the reach kept other
    // parts out; a log found the body 3 to 9 m from the place moved on by speed when driven fast. Of the skinned draws
    // the one with the most primitives is taken, the body: not every draw's first bone is the chassis (a small one's
    // stood turned and 0.3 m off)
    bool DrawnWorldMatrix(void* entity, const float around[3], float reach, float out[16], int* drawCount, float* nearest,
        const float* heading, bool* skinned, float bodyReach)
    {
        // Swapped at the G-buffer's end: the draws just made are the "previous" ones until the next scene
        auto it = Temporal::EntitiesPrevious.find(entity);
        if (drawCount)
            *drawCount = it == Temporal::EntitiesPrevious.end() ? -1 : int(it->second.Draws.size());
        if (nearest)
            *nearest = -1.0f;
        if (it == Temporal::EntitiesPrevious.end())
            return false;
        float best = reach * reach;
        bool found = false;
        UINT bodyPrimitives = 0;
        for (auto& draw : it->second.Draws)
        {
            float m[16];
            if (!TemporalDraws::DrawMatrix(draw, m))
                continue;
            if (heading)
            {
                // A skinned draw is turned by its root bone, the car's own heading: within 60 degrees of the one
                // expected, which a car spun or turned sharply had left by 27 degrees (the expected lagging it). Another
                // part within 25 degrees, wheels and doors turned their own way
                const float flat = std::sqrt(m[4] * m[4] + m[5] * m[5]);
                if (!(flat > 0.5f) || (m[4] * heading[0] + m[5] * heading[1]) / flat < (draw.Bones >= 0 ? 0.5f : 0.9f))
                    continue;
            }
            const float dx = m[12] - around[0], dy = m[13] - around[1], dz = m[14] - around[2];
            const float d2 = dx * dx + dy * dy + dz * dz;
            if (nearest && (*nearest < 0.0f || d2 < *nearest * *nearest))
                *nearest = std::sqrt(d2);
            if (draw.Bones >= 0 && d2 < bodyReach * bodyReach)
            {
                if (draw.PrimitiveCount > bodyPrimitives)
                {
                    bodyPrimitives = draw.PrimitiveCount;
                    std::copy_n(m, 16, out);
                    found = true;
                    if (skinned)
                        *skinned = true;
                }
                continue;
            }
            if (!bodyPrimitives && d2 < best)
            {
                best = d2;
                std::copy_n(m, 16, out);
                found = true;
                if (skinned)
                    *skinned = draw.Bones >= 0;
            }
        }
        return found;
    }

    // Render thread, after the G-buffer pass: where this frame's G-buffer drew the entity, its world matrix's position
    // (a ped's draws, skinned, hold the ped's own there, the pose in the bones), of its draws the one nearest `around`
    // within `reach` metres. nearest, where given: how far the nearest draw stood (-1 none recorded), for the log.
    bool DrawnPosition(void* entity, const float around[3], float reach, float out[3], float* nearest)
    {
        if (nearest)
            *nearest = -1.0f;
        auto it = Temporal::EntitiesPrevious.find(entity);
        if (it == Temporal::EntitiesPrevious.end())
            return false;
        float best = -1.0f;
        for (auto& draw : it->second.Draws)
        {
            float p[3];
            Temporal::DrawPosition(draw.World, nullptr, p);
            const float dx = p[0] - around[0], dy = p[1] - around[1], dz = p[2] - around[2];
            const float d2 = dx * dx + dy * dy + dz * dz;
            if (std::isfinite(d2) && (best < 0.0f || d2 < best))
            {
                best = d2;
                std::copy_n(p, 3, out);
            }
        }
        if (nearest && best >= 0.0f)
            *nearest = std::sqrt(best);
        return best >= 0.0f && best < reach * reach;
    }

    // The box shadows' log: the entity's draws from the last G-buffer, nearest `around` first, at most 12, each with its
    // distance, whether skinned, how its registers held the matrix and its axes (x y z of right, forward and up, a
    // skinned draw's turned by its root bone), the cosine between its forward on the ground and `heading`, and a
    // skinned draw's root bone registers as they were
    std::string DescribeDraws(void* entity, const float around[3], const float* heading)
    {
        auto it = Temporal::EntitiesPrevious.find(entity);
        if (it == Temporal::EntitiesPrevious.end())
            return "no draws";
        struct Line { float d; std::string text; };
        std::vector<Line> lines;
        for (auto& draw : it->second.Draws)
        {
            const float* w = draw.World;
            const bool rows = std::abs(w[12]) + std::abs(w[13]) + std::abs(w[14]) >= std::abs(w[3]) + std::abs(w[7]) + std::abs(w[11]);
            float m[16];
            TemporalDraws::DrawMatrix(draw, m);
            const float dx = m[12] - around[0], dy = m[13] - around[1], dz = m[14] - around[2];
            const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
            const float flat = std::sqrt(m[4] * m[4] + m[5] * m[5]);
            const float cosine = heading && flat > 0.0f ? (m[4] * heading[0] + m[5] * heading[1]) / flat : 0.0f;
            char text[256];
            std::snprintf(text, sizeof(text), "%.2fm %s%s r(%.2f %.2f %.2f) f(%.2f %.2f %.2f) u(%.2f %.2f %.2f) cos %.2f prims %u",
                d, draw.Wheel >= 0 ? "wheel " : draw.Bones >= 0 ? "skinned " : "", rows ? "rows" : "cols", m[0], m[1], m[2], m[4], m[5], m[6], m[8], m[9], m[10],
                cosine, draw.PrimitiveCount);
            std::string line = text;
            if (draw.Bones >= 0 && size_t(draw.Bones) + 12 <= Temporal::BonesPrevious.size())
            {
                const float* b = &Temporal::BonesPrevious[draw.Bones];
                std::snprintf(text, sizeof(text), " bone0 (%.2f %.2f %.2f %.2f) (%.2f %.2f %.2f %.2f) (%.2f %.2f %.2f %.2f)",
                    b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11]);
                line += text;
            }
            lines.push_back({ std::isfinite(d) ? d : 1e9f, line });
        }
        std::sort(lines.begin(), lines.end(), [](const Line& a, const Line& b) { return a.d < b.d; });
        char head[96];
        std::snprintf(head, sizeof(head), "%zu draws, heading %.2f %.2f:", lines.size(), heading ? heading[0] : 0.0f, heading ? heading[1] : 0.0f);
        std::string out = head;
        for (size_t i = 0; i < lines.size() && i < 12; ++i)
        {
            out += " | ";
            out += lines[i].text;
        }
        return out;
    }

    IDirect3DTexture9* GetMotionVectors()
    {
        return SceneFrame && Temporal::MotionFrame == SceneFrame && Temporal::MotionRT.Current()
            ? Temporal::MotionRT.Texture() : nullptr;
    }

    bool HistoryValid()
    {
        return Temporal::ColorHistory.written != 0;
    }

    void LoadShaders(IDirect3DDevice9* device)
    {
        Temporal::LoadShaders(device);
    }

    void CreateResources(uint32_t width, uint32_t height)
    {
        Temporal::CreateResources(width, height);
    }

    // Dynamic resolution: the motion vectors, depth and history at the new render size, between frames
    void ResizeResources(uint32_t width, uint32_t height, RenderScale::ResizeCopies& retained)
    {
        Temporal::ReleaseResources(&retained);
        Temporal::CreateResources(width, height);
    }

    void ReleaseResources()
    {
        Temporal::ReleaseResources();
    }

    bool Resolve(IDirect3DDevice9* device, IDirect3DTexture9* scene, IDirect3DTexture9* outputTexture, IDirect3DSurface9* output)
    {
        if (!Temporal::Resolve(device, scene, outputTexture, output)) return false;
        Temporal::AddRain(output, true);
        return true;
    }

    // The scene of this frame went through the local resolve or the helper
    bool IsSceneResolved()
    {
        return SceneFrame != 0 && Temporal::ResolveFrame == SceneFrame;
    }

    // The filtered scene for the resolve to read, or null if the filter did not run
    IDirect3DTexture9* FilterStipple(IDirect3DTexture9* scene, IDirect3DPixelShader9* filter)
    {
        return Temporal::FilterStipple(scene, filter);
    }

    // A failed early resolve can still be retried during PostFX. Leave rain out
    // of the TAA input until we know which surface will be displayed.
    void FinishRain(IDirect3DSurface9* surface)
    {
        Temporal::AddRain(surface, IsSceneResolved());
    }

    IDirect3DSurface9* UnresolvedSurface(IDirect3DTexture9* source, IDirect3DSurface9* original)
    {
        if (source != Temporal::SceneCopy.Texture()) return original;
        return SceneFrame && Temporal::StippleFrame == SceneFrame && Temporal::SceneCopy.Current()
            ? Temporal::SceneCopy.Surface() : nullptr;
    }

    void KeepStipple(IDirect3DSurface9* scene)
    {
        Temporal::KeepStipple(scene);
    }

    // The scene of this frame was filtered before the resolve
    bool IsStippleFiltered()
    {
        return SceneFrame != 0 && Temporal::StippleFrame == SceneFrame;
    }

    // Depth averaged over the jitter for what reads it after the resolve (depth of field, sun shafts), at the render
    // size, or null when this frame has none
    IDirect3DTexture9* GetSteadyDepth()
    {
        return Temporal::GetSteadyDepth();
    }

    // Called by PostFX once the post processing of the scene is drawn
    void OnPostFXDrawn()
    {
        Temporal::RemoveJitterAfterResolve();
    }

    // Called by PostFX right after the fog pass of the scene
    void OnFogDrawn()
    {
        Temporal::CaptureOpaque();
        Temporal::StabilizeDepth();
    }

    bool RenderPlayerShadowAtlas(IDirect3DDevice9* device, PlayerShadowTileRequest* tiles, uint32_t count,
        bool drawHeadProxy, const float headPos[3])
    {
        return Temporal::RenderPlayerShadowAtlas(device, tiles, count, drawHeadProxy, headPos);
    }

    IDirect3DTexture9* GetPlayerShadowAtlas()
    {
        return Temporal::GetPlayerShadowAtlas();
    }
}
