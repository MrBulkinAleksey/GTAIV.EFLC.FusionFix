module;

#include <common.hxx>
#include <raytracing_scene_protocol.hpp>
#include "FusionLog.hpp"

export module temporal;

import common;
import comvars;
import coronas;
import d3dx9_43;
import screenquad;
import framegeneration;
import hdr;
import renderscale;
import settings;
import timecycext;
import upscaler;
import vtablepatch;
import inireload;

#define IDR_TEMPORAL_VS_RIGID           3001
#define IDR_TEMPORAL_VS_SKINNED         3002
#define IDR_TEMPORAL_PS_VELOCITY        3003
#define IDR_TEMPORAL_VS_BONEWRITE       3004
#define IDR_TEMPORAL_PS_BONEWRITE       3005
#define IDR_TEMPORAL_PS_CAMERA          3006
#define IDR_TEMPORAL_PS_RESOLVE         3007
#define IDR_TEMPORAL_PS_OPAQUE_LUMA     3009
#define IDR_TEMPORAL_PS_REACTIVE        3010
#define IDR_TEMPORAL_PS_RAIN_LAYER      3011
#define IDR_TEMPORAL_PS_RAIN_COMPOSITE  3012
#define IDR_TEMPORAL_PS_STEADY_DEPTH    3013
#define IDR_TEMPORAL_VS_PLAYER_RIGID    3014
#define IDR_TEMPORAL_VS_PLAYER_SKINNED  3015
#define IDR_TEMPORAL_PS_PLAYER_SHADOW   3016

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

        Matrix Inverse() const
        {
            // Gauss-Jordan with partial pivoting
            Matrix a = *this;
            Matrix r = Identity();
            for (int c = 0; c < 4; ++c)
            {
                int pivot = c;
                for (int i = c + 1; i < 4; ++i)
                    if (std::abs(a.m[i][c]) > std::abs(a.m[pivot][c]))
                        pivot = i;
                if (std::abs(a.m[pivot][c]) < 1e-12)
                    return Identity();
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
            return r;
        }
    };
}

export namespace TemporalAA
{
    enum class Mode
    {
        Off, TAA, DLAA, FSR
    };

    // Called at the end of the camera scene's G-buffer pass, whatever the antialiasing, with the device state saved
    // around it: the depth there reads as the G-buffer pass wrote it, which it does not in the lighting phase.
    // The same, before the motion vectors are made from the depth: what is drawn into the G-buffer there (GPU grass)
    // gets the camera's motion, and its depth reaches the resolve, DLAA and FSR. OnGBufferEnd follows, after them.
    inline void (*OnGBufferBeforeMotion)(IDirect3DDevice9* device) = nullptr;
    // Game thread, as the camera scene's G-buffer list is closed: commands appended here run in the pass, after its
    // entities and before the end above (Far Prop Instancing draws its batches there, so they reach the depth and motion)
    inline void (*AppendBeforeSceneEnd)() = nullptr;
    inline void (*OnGBufferEnd)(IDirect3DDevice9* device) = nullptr;
    // Marks the motion vectors' passes for the PostFx profiler (begin, then end), when it is set.
    inline void (*ProfileMotion)(IDirect3DDevice9* device, bool begin) = nullptr;

    struct FrameCamera
    {
        TemporalMath::Matrix View;
        TemporalMath::Matrix Projection;        // as rendered, jittered
        TemporalMath::Matrix ProjectionNoJitter;
        TemporalMath::Matrix ViewProjectionNoJitter;
        float JitterNdc[2]{};                   // P[2][0] and P[2][1] minus their unjittered values
        float JitterPixels[2]{};                // how far the rendered content moved, in pixels (y down)
        float Near = 0.0f;
        float Far = 0.0f;
        float FovY = 0.0f;                      // radians
        int32_t Width = 0;
        int32_t Height = 0;
        uint32_t Frame = 0;
        bool Valid = false;
    };

    // Filled on the render thread when the G-buffer pass starts
    FrameCamera CurrentCamera;
    FrameCamera PreviousCamera;

    // Current and previous poses share one origin. Compose in double before uploading
    // floats so that the motion shader never subtracts large world translations.
    void MotionProjections(float* eye, float* current, float* previous, float* jittered = nullptr)
    {
        const auto world = CurrentCamera.View.Inverse();
        auto origin = TemporalMath::Matrix::Identity();
        for (int i = 0; i < 3; ++i)
        {
            eye[i] = static_cast<float>(world.m[3][i]);
            origin.m[3][i] = eye[i];
        }
        const auto& prior = PreviousCamera.Valid ? PreviousCamera : CurrentCamera;
        (origin * CurrentCamera.ViewProjectionNoJitter).To(current);
        (origin * prior.ViewProjectionNoJitter).To(previous);
        if (jittered)
            (origin * CurrentCamera.View * CurrentCamera.Projection).To(jittered);
    }

    // Render thread frame counter, advanced once per scene
    uint32_t SceneFrame = 0;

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
    bool IsMotionVectorsReady();
    IDirect3DTexture9* GetMotionVectors();
    // [ANTIALIASING] ObjectDepthBias: how much nearer than the G-buffer's depth a pass drawing motion vectors over it
    // writes its own, so the depth test keeps it where its surface is what is seen
    float ObjectDepthBias();
    bool HistoryValid();
    bool IsSceneResolved();
    void OnFogDrawn();
    void OnPostFXDrawn();
}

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
    static inline bool bSkinnedMotionVectors = true;
    static inline float fCameraCutDistance = 25.0f;
    static inline int32_t nDLSSPreset = 0;
    static inline float fFSRSharpness = 0.0f;
    static inline float sharpnessByScale[3]{};
    static inline bool bReactiveMask = true;
    static inline float fReactiveScale = 2.0f;
    static inline float fReactiveMax = 0.75f;
    static inline bool bRainLayer = true;
    static inline bool bSteadyDepth = true;

    static inline HMODULE hm = NULL;

    // ---------------------------------------------------------------------------------------------
    // Resources, owned by PostFX device callbacks

    static inline rage::grcRenderTargetPC* MotionRT = nullptr;
    static inline rage::grcRenderTargetPC* HistoryRT[2] = {};
    static inline rage::grcRenderTargetPC* BoneRT = nullptr;
    static inline rage::grcRenderTargetPC* DepthRT = nullptr;       // standard [0, 1] depth before transparent geometry
    static inline rage::grcRenderTargetPC* OpaqueRT = nullptr;      // scene luminance before transparent geometry
    static inline rage::grcRenderTargetPC* ReactiveRT = nullptr;    // reactive mask for FSR
    static inline rage::grcRenderTargetPC* SteadyDepthRT[2] = {};   // logarithmic depth averaged over the jitter
    static inline uint32_t OpaqueFrame = 0;                          // SceneFrame OpaqueRT was written in
    static inline uint32_t HistoryIndex = 0;
    static inline uint32_t HistoryFrame = 0;          // SceneFrame the history was written in
    static inline int32_t HistoryWidth = 0;
    static inline int32_t HistoryHeight = 0;
    static inline bool bVertexTextureSupported = false;

    static constexpr int32_t BoneTexels = 144;        // 48 bones, 3 rows each
    static constexpr int32_t BoneRows = 512;          // skinned draws per frame with previous bones

    static inline IDirect3DVertexShader9* VelocityRigidVS = nullptr;
    static inline IDirect3DVertexShader9* VelocitySkinnedVS = nullptr;
    static inline IDirect3DPixelShader9* VelocityPS = nullptr;
    static inline IDirect3DVertexShader9* BoneWriteVS = nullptr;
    static inline IDirect3DPixelShader9* BoneWritePS = nullptr;
    static inline IDirect3DPixelShader9* CameraMotionPS = nullptr;
    static inline IDirect3DPixelShader9* ResolvePS = nullptr;
    static inline IDirect3DPixelShader9* OpaqueLumaPS = nullptr;
    static inline IDirect3DPixelShader9* ReactivePS = nullptr;
    static inline IDirect3DPixelShader9* RainLayerPS = nullptr;
    static inline IDirect3DPixelShader9* RainCompositePS = nullptr;
    static inline IDirect3DPixelShader9* SteadyDepthPS = nullptr;
    static inline IDirect3DVertexShader9* PlayerShadowRigidVS = nullptr;
    static inline IDirect3DVertexShader9* PlayerShadowSkinnedVS = nullptr;
    static inline IDirect3DPixelShader9* PlayerShadowPS = nullptr;
    static inline IDirect3DVertexDeclaration9* BoneWriteDecl = nullptr;
    static inline IDirect3DTexture9* PlayerShadowTex = nullptr;
    static inline IDirect3DSurface9* PlayerShadowDS = nullptr;

    static bool ObjectShadersLoaded()
    {
        return VelocityRigidVS && VelocitySkinnedVS && VelocityPS && BoneWriteVS && BoneWritePS && BoneWriteDecl;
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
        loadCompiledShader(IDR_TEMPORAL_VS_SKINNED, VelocitySkinnedVS);
        loadCompiledShader(IDR_TEMPORAL_PS_VELOCITY, VelocityPS);
        loadCompiledShader(IDR_TEMPORAL_VS_BONEWRITE, BoneWriteVS);
        loadCompiledShader(IDR_TEMPORAL_PS_BONEWRITE, BoneWritePS);
        loadCompiledShader(IDR_TEMPORAL_PS_CAMERA, CameraMotionPS);
        loadCompiledShader(IDR_TEMPORAL_PS_RESOLVE, ResolvePS);
        loadCompiledShader(IDR_TEMPORAL_PS_OPAQUE_LUMA, OpaqueLumaPS);
        loadCompiledShader(IDR_TEMPORAL_PS_REACTIVE, ReactivePS);
        loadCompiledShader(IDR_TEMPORAL_PS_RAIN_LAYER, RainLayerPS);
        loadCompiledShader(IDR_TEMPORAL_PS_RAIN_COMPOSITE, RainCompositePS);
        loadCompiledShader(IDR_TEMPORAL_PS_STEADY_DEPTH, SteadyDepthPS);
        loadCompiledShader(IDR_TEMPORAL_VS_PLAYER_RIGID, PlayerShadowRigidVS);
        loadCompiledShader(IDR_TEMPORAL_VS_PLAYER_SKINNED, PlayerShadowSkinnedVS);
        loadCompiledShader(IDR_TEMPORAL_PS_PLAYER_SHADOW, PlayerShadowPS);

        if (!BoneWriteDecl)
        {
            D3DVERTEXELEMENT9 elements[] =
            {
                { 0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
                { 0, 16, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0 },
                D3DDECL_END()
            };
            pDevice->CreateVertexDeclaration(elements, &BoneWriteDecl);
        }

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
        auto desc = rage::OwnRenderTargetDesc(rage::GRCFMT_G16R16F);
        MotionRT = rage::CreateEmptyRenderTarget("TemporalMotion", width, height, 32, desc);

        desc.mFormat = rage::GRCFMT_A16B16G16R16F;
        HistoryRT[0] = rage::CreateEmptyRenderTarget("TemporalHistory0", width, height, 64, desc);
        HistoryRT[1] = rage::CreateEmptyRenderTarget("TemporalHistory1", width, height, 64, desc);

        if (bVertexTextureSupported && bSkinnedMotionVectors)
        {
            desc.mFormat = rage::GRCFMT_A32B32G32R32F;
            BoneRT = rage::CreateEmptyRenderTarget("TemporalBones", BoneTexels, BoneRows, 128, desc);
        }

        desc.mFormat = rage::GRCFMT_R32F;
        DepthRT = rage::CreateEmptyRenderTarget("TemporalDepth", width, height, 32, desc);

        if (bSteadyDepth)
        {
            SteadyDepthRT[0] = rage::CreateEmptyRenderTarget("TemporalSteadyDepth0", width, height, 32, desc);
            SteadyDepthRT[1] = rage::CreateEmptyRenderTarget("TemporalSteadyDepth1", width, height, 32, desc);
        }

        if (bReactiveMask)
        {
            desc.mFormat = rage::GRCFMT_R16F;
            OpaqueRT = rage::CreateEmptyRenderTarget("TemporalOpaque", width, height, 16, desc);
            ReactiveRT = rage::CreateEmptyRenderTarget("TemporalReactive", width, height, 16, desc);
        }

        HistoryWidth = width;
        HistoryHeight = height;
        HistoryFrame = 0;
    }

    static void ReleaseResources(bool resizing = false)
    {
        auto destroy = [](rage::grcRenderTargetPC*& rt)
        {
            if (rt)
            {
                rt->Destroy();
                rt = nullptr;
            }
        };
        destroy(MotionRT);
        destroy(HistoryRT[0]);
        destroy(HistoryRT[1]);
        destroy(BoneRT);
        SAFE_RELEASE(BoneUpload);
        destroy(DepthRT);
        destroy(OpaqueRT);
        destroy(ReactiveRT);
        destroy(SteadyDepthRT[0]);
        destroy(SteadyDepthRT[1]);
        SAFE_RELEASE(PlayerShadowTex);
        SAFE_RELEASE(PlayerShadowDS);
        ClearPlayerShadowCaptures();
        SteadyFrame = 0;
        ReleaseSceneTargets();
        HistoryFrame = 0;
        if (!resizing) UpscalerFrame = 0;
        OpaqueFrame = 0;
        // Declarations by address: one made after the reset at the address of a released one is another. Emptied on
        // the render thread, which reads them; the reset runs on the main thread
        bDeclCacheStale = true;
    }

    static bool MotionReady()
    {
        return MotionRT && MotionRT->mD3DTexture && DepthRT && DepthRT->mD3DTexture && CameraMotionPS;
    }

    static bool LocalResolveReady()
    {
        return HistoryRT[0] && HistoryRT[0]->mD3DTexture && HistoryRT[1] && HistoryRT[1]->mD3DTexture && ResolvePS;
    }

    // ---------------------------------------------------------------------------------------------
    // Jitter, main thread

    static inline std::atomic<uint32_t> ResolveFrame = 0;   // SceneFrame of the last resolve
    static inline std::atomic<uint32_t> PresentFrame = 1;   // every frame, a scene drawn or not; 0 is "never"
    static inline std::atomic<uint32_t> ResolvePresent = 0; // PresentFrame of the last resolve
    static inline uint32_t JitterCounter = 0;

    static float Halton(uint32_t index, uint32_t base)
    {
        float f = 1.0f;
        float r = 0.0f;
        while (index > 0)
        {
            f /= static_cast<float>(base);
            r += f * static_cast<float>(index % base);
            index /= base;
        }
        return r;
    }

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
        // NVIDIA's rule for a lower render size: 8 phases per output pixel area of a rendered pixel
        if (RenderScale::IsActive())
        {
            auto scale = RenderScale::GetScale();
            phases = std::max(phases, static_cast<uint32_t>(std::ceil(8.0f / (scale * scale))));
        }
        // One step of the sequence per game frame. A counter of the calls advanced twice per frame (both camera
        // viewports): every frame got an odd index, and Halton(odd, 2) >= 0.5, so all samples were in the same half
        // of the pixel horizontally.
        auto frame = CTimer::m_frameCount ? *CTimer::m_frameCount : JitterCounter++;
        auto index = (frame % phases) + 1;
        auto jitterX = Halton(index, 2) - 0.5f;
        auto jitterY = Halton(index, 3) - 0.5f;

        // Perspective() copies these projection offsets into P[2][0] and P[2][1]. With P[2][3] = -1 the
        // rendered content moves by -offset in NDC, so this shifts the image right/down by jitterX/jitterY pixels,
        // pixels of the render size.
        auto shiftX = viewport->field_2D8;
        auto shiftY = viewport->field_2DC;
        auto width = static_cast<float>(RenderScale::ToRenderWidth(static_cast<uint32_t>(viewport->mWidth)));
        auto height = static_cast<float>(RenderScale::ToRenderHeight(static_cast<uint32_t>(viewport->mHeight)));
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
            SceneBegin, SceneEnd, EntityBegin, EntityEnd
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
            case Type::EntityBegin: OnEntityBegin(entity); break;
            case Type::EntityEnd: OnEntityEnd(entity); break;
            }
        }

        int32_t GetSize() override
        {
            return sizeof(CTemporalDC);
        }
    };

    static inline bool bBuildingSceneList = false;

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
                Append(CTemporalDC::Type::EntityBegin, entity);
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

    static void OnSceneBegin()
    {
        using namespace TemporalAA;

        RenderScale::BeginScene();

        auto viewport = rage::GetCurrentViewport();
        if (!viewport)
            return;

        ++SceneFrame;

        if (CurrentCamera.Valid)
            PreviousCamera = CurrentCamera;

        FrameCamera camera;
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
        camera.FovY = viewport->mFov * 0.017453292f;
        camera.Frame = SceneFrame;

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
        camera.Valid = viewport->mIsPerspective && camera.Width > 0 && camera.Height > 0 && camera.Near > 0.0f && camera.Far > camera.Near;
        CurrentCamera = camera;

        Upscaler::Update();
        const auto mode = GetMode();
        const bool local = mode == Mode::Off || mode == Mode::TAA;
        NativeRayTracing = local && !RenderScale::IsActive() && Upscaler::IsAvailable(Upscaler::Backend::Native) &&
            Upscaler::RayTracingRequested && Upscaler::RayTracingRequested();
        if (local && !NativeRayTracing && PublishedRT)
            ClearRayTracing();
        BeginCapture();
    }

    // ---------------------------------------------------------------------------------------------
    // Render thread: moving entities

    struct DeclInfo
    {
        uint32_t Streams = 0;
        bool Skinned = false;
    };

    struct DrawRecord
    {
        IDirect3DIndexBuffer9* IndexBuffer = nullptr;
        IDirect3DVertexBuffer9* VertexBuffer = nullptr;
        UINT StartIndex = 0;
        UINT PrimitiveCount = 0;
        UINT NumVertices = 0;
        float World[16]{};
        int32_t Bones = -1;            // offset in the bone pool of the same frame
    };

    struct EntityRecord
    {
        std::vector<DrawRecord> Draws;
    };

    static constexpr uint32_t MaxStreams = 4;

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
        int32_t Bones = -1;             // current bones, offset in the current bone pool
        int32_t PrevBones = -1;         // previous bones, offset in the previous bone pool
        int32_t BoneRow = -1;
    };

    static inline std::unordered_map<IDirect3DVertexDeclaration9*, DeclInfo> DeclCache;
    static inline std::atomic<bool> bDeclCacheStale = false;
    static inline std::unordered_map<void*, EntityRecord> EntitiesCurrent;
    static inline std::unordered_map<void*, EntityRecord> EntitiesPrevious;
    static inline std::vector<float> BonesCurrent;
    static inline std::vector<float> BonesPrevious;
    static inline std::vector<Capture> Captures;
    static inline std::vector<Capture> PlayerShadowCaptures;
    static inline std::vector<float> PlayerShadowBones;
    static inline void* PlayerShadowEntity = nullptr;
    static inline bool bCapturingPlayerShadow = false;
    static inline std::vector<void*> EntityStack;
    static inline IDirect3DSurface9* SceneDepthSurface = nullptr;
    static inline bool bCapturing = false;
    static inline DWORD RenderThreadId = 0;
    static inline thread_local bool bInternalDraw = false;

    static void ClearPlayerShadowCaptures()
    {
        for (auto& capture : PlayerShadowCaptures)
        {
            SAFE_RELEASE(capture.Decl);
            SAFE_RELEASE(capture.Indices);
            for (uint32_t i = 0; i < capture.StreamCount; ++i)
                SAFE_RELEASE(capture.Streams[i]);
        }
        PlayerShadowCaptures.clear();
        PlayerShadowBones.clear();
    }

    static void BeginCapture()
    {
        EndCaptureCleanup();
        ClearPlayerShadowCaptures();
        if (bDeclCacheStale.exchange(false))
            DeclCache.clear();

        bCapturing = TemporalAA::NeedsSceneResolve() && TemporalAA::CurrentCamera.Valid && MotionReady() && bObjectMotionVectors && ObjectShadersLoaded();
        bCapturingPlayerShadow = TemporalAA::bWantPlayerShadowCaptures.load(std::memory_order_relaxed);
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
        for (auto& capture : Captures)
        {
            SAFE_RELEASE(capture.Decl);
            for (auto& stream : capture.Streams)
                SAFE_RELEASE(stream);
            SAFE_RELEASE(capture.Indices);
        }
        Captures.clear();
        EntityStack.clear();
        SAFE_RELEASE(SceneDepthSurface);
    }

    static void OnEntityBegin(void* entity)
    {
        if (bCapturing || bCapturingPlayerShadow)
            EntityStack.push_back(entity);
    }

    static void OnEntityEnd(void* entity)
    {
        if ((bCapturing || bCapturingPlayerShadow) && !EntityStack.empty())
            EntityStack.pop_back();
    }

    static const DeclInfo& GetDeclInfo(IDirect3DVertexDeclaration9* decl)
    {
        auto it = DeclCache.find(decl);
        if (it != DeclCache.end())
            return it->second;

        DeclInfo info;
        D3DVERTEXELEMENT9 elements[MAXD3DDECLLENGTH]{};
        UINT count = 0;
        if (decl && decl->GetDeclaration(elements, &count) == S_OK)
        {
            for (UINT i = 0; i < count && elements[i].Stream != 0xFF; ++i)
            {
                info.Streams = std::max<uint32_t>(info.Streams, elements[i].Stream + 1u);
                if (elements[i].Usage == D3DDECLUSAGE_BLENDINDICES)
                    info.Skinned = true;
            }
        }
        return DeclCache.emplace(decl, info).first->second;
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
        return d.Bones >= 0 && static_cast<size_t>(d.Bones + BoneTexels * 4) <= BonesPrevious.size() ? &BonesPrevious[d.Bones] : nullptr;
    }

    // The same draw in the previous frame: the same mesh, and of those, a car's four wheels drawing one, the one that
    // stood nearest (the same place in the entity's list first, as a tie). By the list's place alone, a draw more or
    // fewer before them (lights, damage, a LOD) took another wheel's matrix, and the wheel smeared towards it.
    static const DrawRecord* FindPrevious(void* entity, size_t ordinal, const DrawRecord& current)
    {
        auto it = EntitiesPrevious.find(entity);
        if (it == EntitiesPrevious.end())
            return nullptr;

        auto& draws = it->second.Draws;
        auto matches = [&](const DrawRecord& d)
        {
            return d.IndexBuffer == current.IndexBuffer && d.VertexBuffer == current.VertexBuffer && d.StartIndex == current.StartIndex &&
                d.PrimitiveCount == current.PrimitiveCount;
        };

        float position[3];
        const float* bones = current.Bones >= 0 && static_cast<size_t>(current.Bones + BoneTexels * 4) <= BonesCurrent.size() ? &BonesCurrent[current.Bones] : nullptr;
        DrawPosition(current.World, bones, position);
        auto distance = [&](const DrawRecord& d)
        {
            float p[3];
            DrawPosition(d.World, PreviousBones(d), p);
            return (p[0] - position[0]) * (p[0] - position[0]) + (p[1] - position[1]) * (p[1] - position[1]) + (p[2] - position[2]) * (p[2] - position[2]);
        };

        const DrawRecord* best = ordinal < draws.size() && matches(draws[ordinal]) ? &draws[ordinal] : nullptr;
        float bestDistance = best ? distance(*best) : 0.0f;
        for (auto& d : draws)
        {
            if (&d == best || !matches(d))
                continue;
            const float dd = distance(d);
            if (!best || dd < bestDistance)
            {
                best = &d;
                bestDistance = dd;
            }
        }
        return best;
    }

    static void CaptureDraw(IDirect3DDevice9* device, D3DPRIMITIVETYPE type, INT baseVertex, UINT minIndex, UINT numVertices, UINT startIndex, UINT primitiveCount)
    {
        if (type != D3DPT_TRIANGLELIST && type != D3DPT_TRIANGLESTRIP)
            return;

        auto entity = EntityStack.back();
        if (!bCapturing && entity != PlayerShadowEntity) return;

        // What every draw is recorded with: most entities stand still, and the rest of the state is taken only for
        // the draws that moved
        IDirect3DVertexDeclaration9* decl = nullptr;
        if (device->GetVertexDeclaration(&decl) != S_OK || !decl)
            return;
        IDirect3DIndexBuffer9* indices = nullptr;
        device->GetIndices(&indices);
        if (!indices)
        {
            decl->Release();
            return;
        }
        IDirect3DVertexBuffer9* stream0 = nullptr;
        UINT offset0 = 0, stride0 = 0;
        device->GetStreamSource(0, &stream0, &offset0, &stride0);

        auto& declInfo = GetDeclInfo(decl);

        // Capture player ped draws for the player silhouette shadow atlas even when standing still or when TAA is off.
        if (bCapturingPlayerShadow && entity == PlayerShadowEntity && PlayerShadowCaptures.size() < 48)
        {
            Capture pc{};
            pc.Decl = decl;
            pc.Decl->AddRef();
            pc.Indices = indices;
            pc.Indices->AddRef();
            pc.Type = type;
            pc.BaseVertex = baseVertex;
            pc.MinIndex = minIndex;
            pc.NumVertices = numVertices;
            pc.StartIndex = startIndex;
            pc.PrimitiveCount = primitiveCount;
            pc.StreamCount = std::min(declInfo.Streams, MaxStreams);
            pc.Skinned = declInfo.Skinned;
            device->GetVertexShaderConstantF(0, pc.World, 4);
            if (declInfo.Skinned)
            {
                pc.Bones = static_cast<int32_t>(PlayerShadowBones.size());
                PlayerShadowBones.resize(PlayerShadowBones.size() + BoneTexels * 4);
                device->GetVertexShaderConstantF(64, &PlayerShadowBones[pc.Bones], BoneTexels);
            }
            if (pc.StreamCount > 0)
            {
                pc.Streams[0] = stream0;
                if (pc.Streams[0])
                    pc.Streams[0]->AddRef();
                pc.Offsets[0] = offset0;
                pc.Strides[0] = stride0;
                for (uint32_t i = 1; i < pc.StreamCount; ++i)
                    device->GetStreamSource(i, &pc.Streams[i], &pc.Offsets[i], &pc.Strides[i]);
            }
            device->GetRenderState(D3DRS_CULLMODE, &pc.CullMode);
            PlayerShadowCaptures.push_back(pc);
        }

        if (!bCapturing)
        {
            decl->Release();
            indices->Release();
            SAFE_RELEASE(stream0);
            return;
        }

        DrawRecord draw;
        draw.IndexBuffer = indices;
        draw.VertexBuffer = stream0;
        draw.StartIndex = startIndex;
        draw.PrimitiveCount = primitiveCount;
        draw.NumVertices = numVertices;
        device->GetVertexShaderConstantF(0, draw.World, 4);
        if (declInfo.Skinned)
        {
            draw.Bones = static_cast<int32_t>(BonesCurrent.size());
            BonesCurrent.resize(BonesCurrent.size() + BoneTexels * 4);
            device->GetVertexShaderConstantF(64, &BonesCurrent[draw.Bones], BoneTexels);
        }

        // Record this frame's draw for the next frame
        auto& record = EntitiesCurrent[entity];
        auto ordinal = record.Draws.size();
        record.Draws.push_back(draw);

        // Only draws that moved since the previous frame need their own motion vectors, the rest is
        // covered by the camera motion reprojected from depth
        auto previous = FindPrevious(entity, ordinal, draw);
        bool moved = false;
        int32_t prevBones = -1;
        if (previous)
        {
            moved = std::memcmp(previous->World, draw.World, sizeof(draw.World)) != 0;

            if (declInfo.Skinned && previous->Bones >= 0 && static_cast<size_t>(previous->Bones + BoneTexels * 4) <= BonesPrevious.size())
            {
                prevBones = previous->Bones;
                if (!moved)
                    moved = std::memcmp(&BonesPrevious[prevBones], &BonesCurrent[draw.Bones], BoneTexels * 4 * sizeof(float)) != 0;
            }
        }

        if (!moved)
        {
            decl->Release();
            indices->Release();
            SAFE_RELEASE(stream0);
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
        capture.StreamCount = std::min(declInfo.Streams, MaxStreams);
        capture.Skinned = declInfo.Skinned;
        capture.Bones = draw.Bones;
        capture.PrevBones = prevBones;
        std::memcpy(capture.World, draw.World, sizeof(capture.World));
        std::memcpy(capture.PrevWorld, previous->World, sizeof(capture.PrevWorld));

        capture.Streams[0] = stream0;
        capture.Offsets[0] = offset0;
        capture.Strides[0] = stride0;
        for (uint32_t i = 1; i < capture.StreamCount; ++i)
            device->GetStreamSource(i, &capture.Streams[i], &capture.Offsets[i], &capture.Strides[i]);
        if (capture.StreamCount == 0)
            SAFE_RELEASE(capture.Streams[0]);

        device->GetVertexShaderConstantF(8, capture.WorldViewProj, 4);
        device->GetRenderState(D3DRS_CULLMODE, &capture.CullMode);

        if (!SceneDepthSurface)
            device->GetDepthStencilSurface(&SceneDepthSurface);

        Captures.push_back(capture);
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

    struct StateBackup
    {
        IDirect3DDevice9* device = nullptr;
        IDirect3DSurface9* rt[4]{};
        IDirect3DSurface9* ds = nullptr;
        D3DVIEWPORT9 viewport{};
        IDirect3DVertexShader9* vs = nullptr;
        IDirect3DPixelShader9* ps = nullptr;
        IDirect3DVertexDeclaration9* decl = nullptr;
        DWORD fvf = 0;
        IDirect3DVertexBuffer9* streams[MaxStreams]{};
        UINT offsets[MaxStreams]{};
        UINT strides[MaxStreams]{};
        IDirect3DIndexBuffer9* indices = nullptr;
        IDirect3DBaseTexture9* texture0 = nullptr;
        IDirect3DBaseTexture9* vertexTexture0 = nullptr;
        float vsConstants[22 * 4]{};
        float vsBones[BoneTexels * 4]{};
        float psConstants[7 * 4]{};

        static constexpr D3DRENDERSTATETYPE RenderStates[] =
        {
            D3DRS_ZENABLE, D3DRS_ZWRITEENABLE, D3DRS_ZFUNC, D3DRS_ALPHABLENDENABLE, D3DRS_ALPHATESTENABLE,
            D3DRS_STENCILENABLE, D3DRS_TWOSIDEDSTENCILMODE, D3DRS_CULLMODE, D3DRS_COLORWRITEENABLE, D3DRS_COLORWRITEENABLE1,
            D3DRS_SCISSORTESTENABLE, D3DRS_SRGBWRITEENABLE, D3DRS_FILLMODE, D3DRS_CLIPPLANEENABLE,
            D3DRS_POINTSIZE, D3DRS_POINTSCALEENABLE, D3DRS_POINTSPRITEENABLE, D3DRS_DEPTHBIAS,
            D3DRS_SLOPESCALEDEPTHBIAS, D3DRS_FOGENABLE, D3DRS_MULTISAMPLEANTIALIAS, D3DRS_SEPARATEALPHABLENDENABLE,
            D3DRS_SRCBLEND, D3DRS_DESTBLEND, D3DRS_BLENDOP,
        };
        DWORD renderStates[std::size(RenderStates)]{};

        static constexpr D3DSAMPLERSTATETYPE SamplerStates[] =
        {
            D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV, D3DSAMP_MINFILTER, D3DSAMP_MAGFILTER, D3DSAMP_MIPFILTER, D3DSAMP_SRGBTEXTURE,
        };
        DWORD samplerStates0[std::size(SamplerStates)]{};
        DWORD vertexSamplerStates0[std::size(SamplerStates)]{};

        explicit StateBackup(IDirect3DDevice9* dev) : device(dev)
        {
            for (DWORD i = 0; i < 4; ++i)
                device->GetRenderTarget(i, &rt[i]);
            device->GetDepthStencilSurface(&ds);
            device->GetViewport(&viewport);
            device->GetVertexShader(&vs);
            device->GetPixelShader(&ps);
            device->GetVertexDeclaration(&decl);
            device->GetFVF(&fvf);
            for (DWORD i = 0; i < MaxStreams; ++i)
                device->GetStreamSource(i, &streams[i], &offsets[i], &strides[i]);
            device->GetIndices(&indices);
            device->GetTexture(0, &texture0);
            device->GetTexture(D3DVERTEXTEXTURESAMPLER0, &vertexTexture0);
            device->GetVertexShaderConstantF(0, vsConstants, 22);
            device->GetVertexShaderConstantF(64, vsBones, BoneTexels);
            device->GetPixelShaderConstantF(0, psConstants, 7);
            for (size_t i = 0; i < std::size(RenderStates); ++i)
                device->GetRenderState(RenderStates[i], &renderStates[i]);
            for (size_t i = 0; i < std::size(SamplerStates); ++i)
            {
                device->GetSamplerState(0, SamplerStates[i], &samplerStates0[i]);
                device->GetSamplerState(D3DVERTEXTEXTURESAMPLER0, SamplerStates[i], &vertexSamplerStates0[i]);
            }
        }

        ~StateBackup()
        {
            for (DWORD i = 0; i < 4; ++i)
                device->SetRenderTarget(i, rt[i]);
            device->SetDepthStencilSurface(ds);
            device->SetViewport(&viewport);
            device->SetVertexShader(vs);
            device->SetPixelShader(ps);
            if (decl)
                device->SetVertexDeclaration(decl);
            else
                device->SetFVF(fvf);
            for (DWORD i = 0; i < MaxStreams; ++i)
                device->SetStreamSource(i, streams[i], offsets[i], strides[i]);
            device->SetIndices(indices);
            device->SetTexture(0, texture0);
            device->SetTexture(D3DVERTEXTEXTURESAMPLER0, vertexTexture0);
            device->SetVertexShaderConstantF(0, vsConstants, 22);
            device->SetVertexShaderConstantF(64, vsBones, BoneTexels);
            device->SetPixelShaderConstantF(0, psConstants, 7);
            for (size_t i = 0; i < std::size(RenderStates); ++i)
                device->SetRenderState(RenderStates[i], renderStates[i]);
            for (size_t i = 0; i < std::size(SamplerStates); ++i)
            {
                device->SetSamplerState(0, SamplerStates[i], samplerStates0[i]);
                device->SetSamplerState(D3DVERTEXTEXTURESAMPLER0, SamplerStates[i], vertexSamplerStates0[i]);
            }

            for (auto& s : rt)
                SAFE_RELEASE(s);
            SAFE_RELEASE(ds);
            SAFE_RELEASE(vs);
            SAFE_RELEASE(ps);
            SAFE_RELEASE(decl);
            for (auto& s : streams)
                SAFE_RELEASE(s);
            SAFE_RELEASE(indices);
            SAFE_RELEASE(texture0);
            SAFE_RELEASE(vertexTexture0);
        }
    };

    // A sampler's texture and states, put back when it goes out of scope (StateBackup keeps sampler 0 only)
    struct SamplerBackup
    {
        IDirect3DDevice9* device = nullptr;
        DWORD sampler = 0;
        IDirect3DBaseTexture9* texture = nullptr;
        DWORD states[std::size(StateBackup::SamplerStates)]{};

        SamplerBackup(IDirect3DDevice9* dev, DWORD s) : device(dev), sampler(s)
        {
            device->GetTexture(sampler, &texture);
            for (size_t i = 0; i < std::size(states); ++i)
                device->GetSamplerState(sampler, StateBackup::SamplerStates[i], &states[i]);
        }

        ~SamplerBackup()
        {
            device->SetTexture(sampler, texture);
            for (size_t i = 0; i < std::size(states); ++i)
                device->SetSamplerState(sampler, StateBackup::SamplerStates[i], states[i]);
            SAFE_RELEASE(texture);
        }
    };

    static void BindSampler(IDirect3DDevice9* device, DWORD sampler, IDirect3DBaseTexture9* texture, D3DTEXTUREFILTERTYPE filter)
    {
        device->SetTexture(sampler, texture);
        device->SetSamplerState(sampler, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        device->SetSamplerState(sampler, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
        device->SetSamplerState(sampler, D3DSAMP_MINFILTER, filter);
        device->SetSamplerState(sampler, D3DSAMP_MAGFILTER, filter);
        device->SetSamplerState(sampler, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
        device->SetSamplerState(sampler, D3DSAMP_SRGBTEXTURE, FALSE);
    }

    static HRESULT DrawFullscreen(IDirect3DDevice9* device, float width, float height)
    {
        device->SetVertexShader(nullptr);
        device->SetFVF(kScreenVertexFVF);
        return ScreenQuad::Full(width, height).Draw(device);
    }

    // Render states of a plain fullscreen pass, StateBackup restores them
    static void SetFullscreenStates(IDirect3DDevice9* device, DWORD colorWrite = 0x0F)
    {
        device->SetRenderState(D3DRS_ZENABLE, FALSE);
        device->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
        device->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
        device->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
        device->SetRenderState(D3DRS_STENCILENABLE, FALSE);
        device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
        device->SetRenderState(D3DRS_COLORWRITEENABLE, colorWrite);
        device->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
        device->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
        device->SetRenderState(D3DRS_FILLMODE, D3DFILL_SOLID);
        device->SetRenderState(D3DRS_CLIPPLANEENABLE, 0);
    }

    static void OnSceneEnd()
    {
        using namespace TemporalAA;

        bool capturing = bCapturing;
        bCapturing = bCapturingPlayerShadow = false;

        auto device = RageDirect3DDevice9::GetRuntimeDevice();
        if (device && OnGBufferBeforeMotion)
        {
            bInternalDraw = true;
            {
                StateBackup backup(device);
                OnGBufferBeforeMotion(device);
            }
            bInternalDraw = false;
        }
        if (device && NeedsSceneResolve() && CurrentCamera.Valid && MotionReady())
        {
            bInternalDraw = true;
            {
                StateBackup backup(device);
                if (ProfileMotion)
                    ProfileMotion(device, true);
                if (RenderCameraMotion(device))
                {
                    if (capturing && !Captures.empty())
                        RenderObjectMotion(device);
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
                StateBackup backup(device);
                OnGBufferEnd(device);
            }
            bInternalDraw = false;
        }

        EndCaptureCleanup();

        // Keep the draws of this frame for the next one. The records of the frame before are reused, their memory
        // kept; those of entities not drawn this frame go.
        std::swap(EntitiesPrevious, EntitiesCurrent);
        for (auto it = EntitiesCurrent.begin(); it != EntitiesCurrent.end();)
        {
            auto drawn = EntitiesPrevious.find(it->first);
            if (drawn == EntitiesPrevious.end() || drawn->second.Draws.empty())
                it = EntitiesCurrent.erase(it);
            else
            {
                it->second.Draws.clear();
                ++it;
            }
        }
        std::swap(BonesPrevious, BonesCurrent);
        BonesCurrent.clear();
    }

    static inline uint32_t MotionFrame = 0;

    static bool RenderCameraMotion(IDirect3DDevice9* device)
    {
        using namespace TemporalAA;

        auto depthRT = rage::grcTextureFactoryPC::GetRTByName("_DEFERRED_GBUFFER_3_");
        if (!depthRT || !depthRT->mD3DTexture)
            return false;

        IDirect3DSurface9* motionSurface = nullptr;
        MotionRT->mD3DTexture->GetSurfaceLevel(0, &motionSurface);
        if (!motionSurface)
            return false;

        auto& camera = CurrentCamera;
        auto& previous = PreviousCamera.Valid ? PreviousCamera : CurrentCamera;

        // current view space -> previous clip space, without jitter
        auto reproject = camera.View.Inverse() * previous.View * previous.ProjectionNoJitter;

        float constants[7 * 4]{};
        constants[0] = static_cast<float>(camera.Projection.m[0][0]);
        constants[1] = static_cast<float>(camera.Projection.m[1][1]);
        constants[2] = static_cast<float>(camera.Projection.m[2][0]);
        constants[3] = static_cast<float>(camera.Projection.m[2][1]);
        constants[4] = camera.JitterNdc[0];
        constants[5] = camera.JitterNdc[1];
        constants[6] = camera.Near;
        constants[7] = std::log2(camera.Far / camera.Near);
        reproject.To(&constants[8]);
        constants[24] = camera.Far;

        // The same depth, as standard [0, 1] depth, for the resolve, DLAA and FSR, into the second target: both are
        // the render size and 32 bits a pixel
        IDirect3DSurface9* depthSurface = nullptr;
        if (FAILED(DepthRT->mD3DTexture->GetSurfaceLevel(0, &depthSurface)) || !depthSurface ||
            FAILED(device->SetRenderTarget(0, motionSurface)) || FAILED(device->SetRenderTarget(1, depthSurface)))
        {
            motionSurface->Release();
            SAFE_RELEASE(depthSurface);
            return false;
        }
        for (DWORD i = 2; i < 4; ++i)
            device->SetRenderTarget(i, nullptr);
        device->SetDepthStencilSurface(nullptr);
        SetFullscreenStates(device, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN);
        device->SetRenderState(D3DRS_COLORWRITEENABLE1, 0x0F);

        device->SetTexture(0, depthRT->mD3DTexture);
        device->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        device->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
        device->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
        device->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
        device->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
        device->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);

        const bool drawn = SUCCEEDED(device->SetPixelShader(CameraMotionPS)) &&
            SUCCEEDED(device->SetPixelShaderConstantF(0, constants, 7)) &&
            SUCCEEDED(DrawFullscreen(device, static_cast<float>(MotionRT->mWidth), static_cast<float>(MotionRT->mHeight)));
        motionSurface->Release();
        SAFE_RELEASE(depthSurface);
        device->SetRenderTarget(1, nullptr);

        device->SetTexture(0, nullptr);
        return drawn;
    }

    // The previous bones go to BoneRT from a system memory copy (UpdateSurface), a row of BoneTexels for each skinned
    // capture: a point list of BoneTexels vertices a capture, made and sent through DrawPrimitiveUP each frame, was 2.3%
    // of the render thread looking at a busy street (profile at Firefly Island, 2026-10-28)
    static inline IDirect3DSurface9* BoneUpload = nullptr;

    static void UploadPreviousBones(IDirect3DDevice9* device)
    {
        if (!BoneRT || !BoneRT->mD3DTexture || !bVertexTextureSupported)
            return;

        if (!BoneUpload && FAILED(device->CreateOffscreenPlainSurface(BoneTexels, BoneRows, D3DFMT_A32B32G32R32F, D3DPOOL_SYSTEMMEM, &BoneUpload, nullptr)))
        {
            BoneUpload = nullptr;
            return;
        }

        int32_t rows = 0;
        D3DLOCKED_RECT locked{};
        for (auto& capture : Captures)
        {
            if (!capture.Skinned || capture.PrevBones < 0)
                continue;
            if (rows >= BoneRows)
                break;
            if (!rows && FAILED(BoneUpload->LockRect(&locked, nullptr, 0)))
                return;

            capture.BoneRow = rows;
            std::memcpy(static_cast<uint8_t*>(locked.pBits) + rows * locked.Pitch, &BonesPrevious[capture.PrevBones], BoneTexels * 4 * sizeof(float));
            ++rows;
        }

        if (!rows)
            return;
        BoneUpload->UnlockRect();

        IDirect3DSurface9* boneSurface = nullptr;
        BoneRT->mD3DTexture->GetSurfaceLevel(0, &boneSurface);
        if (!boneSurface)
            return;
        const RECT rect = { 0, 0, BoneTexels, rows };
        const POINT origin = { 0, 0 };
        device->UpdateSurface(BoneUpload, &rect, boneSurface, &origin);
        boneSurface->Release();
    }

    static void RenderObjectMotion(IDirect3DDevice9* device)
    {
        using namespace TemporalAA;

        if (!SceneDepthSurface)
            return;

        if (bSkinnedMotionVectors)
            UploadPreviousBones(device);

        IDirect3DSurface9* motionSurface = nullptr;
        MotionRT->mD3DTexture->GetSurfaceLevel(0, &motionSurface);
        if (!motionSurface)
            return;

        auto& camera = CurrentCamera;

        float eye[3], viewProjections[8 * 4];
        MotionProjections(eye, viewProjections, viewProjections + 16);

        float depthParams[4] =
        {
            1.0f / camera.Near,
            1.0f / std::log2(camera.Far / camera.Near),
            fObjectDepthBias,
            0.0f,
        };

        device->SetRenderTarget(0, motionSurface);
        device->SetDepthStencilSurface(SceneDepthSurface);
        device->SetRenderState(D3DRS_ZENABLE, TRUE);
        device->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
        device->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
        device->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
        device->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
        device->SetRenderState(D3DRS_STENCILENABLE, FALSE);
        device->SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN);
        device->SetRenderState(D3DRS_DEPTHBIAS, 0);
        device->SetRenderState(D3DRS_SLOPESCALEDEPTHBIAS, 0);

        device->SetPixelShader(VelocityPS);
        device->SetPixelShaderConstantF(0, depthParams, 1);
        device->SetVertexShaderConstantF(12, viewProjections, 8);

        if (BoneRT && BoneRT->mD3DTexture)
        {
            device->SetTexture(D3DVERTEXTEXTURESAMPLER0, BoneRT->mD3DTexture);
            device->SetSamplerState(D3DVERTEXTEXTURESAMPLER0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
            device->SetSamplerState(D3DVERTEXTEXTURESAMPLER0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
            device->SetSamplerState(D3DVERTEXTEXTURESAMPLER0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
            device->SetSamplerState(D3DVERTEXTEXTURESAMPLER0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
            device->SetSamplerState(D3DVERTEXTEXTURESAMPLER0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
        }

        for (auto& capture : Captures)
        {
            device->SetVertexDeclaration(capture.Decl);
            for (uint32_t i = 0; i < capture.StreamCount; ++i)
                device->SetStreamSource(i, capture.Streams[i], capture.Offsets[i], capture.Strides[i]);
            device->SetIndices(capture.Indices);
            device->SetRenderState(D3DRS_CULLMODE, capture.CullMode);

            float poses[32];
            std::memcpy(poses, capture.World, sizeof(capture.World));
            std::memcpy(poses + 16, capture.PrevWorld, sizeof(capture.PrevWorld));
            for (int axis = 0; axis < 3; ++axis)
            {
                poses[12 + axis] -= eye[axis];
                poses[28 + axis] -= eye[axis];
            }
            device->SetVertexShaderConstantF(0, poses, 8);
            device->SetVertexShaderConstantF(8, capture.WorldViewProj, 4);

            if (capture.Skinned)
            {
                float boneParams[4] =
                {
                    (static_cast<float>(std::max(capture.BoneRow, 0)) + 0.5f) / static_cast<float>(BoneRows),
                    1.0f / static_cast<float>(BoneTexels),
                    capture.BoneRow >= 0 ? 1.0f : 0.0f,
                    0.0f,
                };
                device->SetVertexShaderConstantF(20, boneParams, 1);
                device->SetVertexShaderConstantF(64, &BonesCurrent[capture.Bones], BoneTexels);
                device->SetVertexShader(VelocitySkinnedVS);
            }
            else
            {
                device->SetVertexShader(VelocityRigidVS);
            }

            device->DrawIndexedPrimitive(capture.Type, capture.BaseVertex, capture.MinIndex, capture.NumVertices, capture.StartIndex, capture.PrimitiveCount);
        }

        device->SetTexture(D3DVERTEXTEXTURESAMPLER0, nullptr);
        motionSurface->Release();
    }

    static bool RenderPlayerShadowAtlas(IDirect3DDevice9* device, TemporalAA::PlayerShadowTileRequest* tiles, uint32_t count,
        bool drawHeadProxy, const float headPos[3])
    {
        if (!device || !tiles || count == 0 || PlayerShadowCaptures.empty())
            return false;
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

        StateBackup backup(device);
        for (DWORD i = 1; i < 4; ++i)
            device->SetRenderTarget(i, nullptr);
        const HRESULT bound = device->SetRenderTarget(0, atlasSurf);
        atlasSurf->Release();
        if (FAILED(bound) || FAILED(device->SetDepthStencilSurface(PlayerShadowDS)))
            return false;
        D3DVIEWPORT9 fullVP{ 0, 0, AtlasW, AtlasH, 0.0f, 1.0f };
        device->SetViewport(&fullVP);
        device->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
        device->SetRenderState(D3DRS_ZENABLE, TRUE);
        device->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
        device->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
        device->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
        device->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
        device->SetRenderState(D3DRS_STENCILENABLE, FALSE);
        device->SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED);
        if (FAILED(device->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0, 1.0f, 0)))
            return false;
        bInternalDraw = true;
        device->SetPixelShader(PlayerShadowPS);

        const uint32_t tileCount = std::min<uint32_t>(count, 8);
        for (uint32_t k = 0; k < tileCount; ++k)
        {
            auto& req = tiles[k];
            const float dx = req.PlayerCentre[0] - req.LightPos[0];
            const float dy = req.PlayerCentre[1] - req.LightPos[1];
            const float dz = req.PlayerCentre[2] - req.LightPos[2];
            const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (dist < 0.25f)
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

            // Output rows for deferred_lighting pixel shader:
            // u = dp4(P, OutRow0) / w, v = dp4(P, OutRow1) / w, w = dp4(P, OutRow2)
            req.OutRow0[0] = 0.5f * (rx * sx + fx);
            req.OutRow0[1] = 0.5f * (ry * sx + fy);
            req.OutRow0[2] = 0.5f * (rz * sx + fz);
            req.OutRow0[3] = -0.5f * (dotRL * sx + dotFL);
            req.OutRow1[0] = 0.5f * (-cux * sy + fx);
            req.OutRow1[1] = 0.5f * (-cuy * sy + fy);
            req.OutRow1[2] = 0.5f * (-cuz * sy + fz);
            req.OutRow1[3] = 0.5f * (dotUL * sy - dotFL);
            req.OutRow2[0] = fx;
            req.OutRow2[1] = fy;
            req.OutRow2[2] = fz;
            req.OutRow2[3] = -dotFL;
            req.OutTileOrigin[0] = float(k & 3u) * 0.25f;
            req.OutTileOrigin[1] = float(k >> 2) * 0.5f;

            D3DVIEWPORT9 tileVP{ (k & 3u) * TileW, (k >> 2) * TileH, TileW, TileH, 0.0f, 1.0f };
            device->SetViewport(&tileVP);
            const float lightPos4[4] = { req.LightPos[0], req.LightPos[1], req.LightPos[2], 0.0f };
            const float lightFwd4[4] = { fx, fy, fz, 0.0f };
            device->SetVertexShaderConstantF(8, vp, 4);
            device->SetVertexShaderConstantF(20, lightPos4, 1);
            device->SetVertexShaderConstantF(21, lightFwd4, 1);

            for (const auto& capture : PlayerShadowCaptures)
            {
                device->SetVertexDeclaration(capture.Decl);
                for (uint32_t i = 0; i < capture.StreamCount; ++i)
                    device->SetStreamSource(i, capture.Streams[i], capture.Offsets[i], capture.Strides[i]);
                device->SetIndices(capture.Indices);
                device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
                device->SetVertexShaderConstantF(0, capture.World, 4);
                if (capture.Skinned && capture.Bones >= 0 && static_cast<size_t>(capture.Bones + BoneTexels * 4) <= PlayerShadowBones.size())
                {
                    device->SetVertexShaderConstantF(64, &PlayerShadowBones[capture.Bones], BoneTexels);
                    device->SetVertexShader(PlayerShadowSkinnedVS);
                }
                else
                {
                    device->SetVertexShader(PlayerShadowRigidVS);
                }
                device->DrawIndexedPrimitive(capture.Type, capture.BaseVertex, capture.MinIndex, capture.NumVertices, capture.StartIndex, capture.PrimitiveCount);
            }

            // In first-person mode the head components are hidden during G-buffer, so draw a small head octahedron proxy.
            if (drawHeadProxy && headPos)
            {
                constexpr float r = 0.115f;
                const float cx = headPos[0], cy = headPos[1], cz = headPos[2];
                const float v[6][3] =
                {
                    { cx + r, cy, cz }, { cx - r, cy, cz },
                    { cx, cy + r, cz }, { cx, cy - r, cz },
                    { cx, cy, cz + r * 1.15f }, { cx, cy, cz - r * 1.15f }
                };
                static constexpr int idx[8][3] =
                {
                    { 4, 0, 2 }, { 4, 2, 1 }, { 4, 1, 3 }, { 4, 3, 0 },
                    { 5, 2, 0 }, { 5, 1, 2 }, { 5, 3, 1 }, { 5, 0, 3 }
                };
                float tris[24][3];
                for (int t = 0; t < 8; ++t)
                    for (int c = 0; c < 3; ++c)
                        std::memcpy(tris[t * 3 + c], v[idx[t][c]], sizeof(float) * 3);
                const float identity[16] = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 };
                device->SetVertexShaderConstantF(0, identity, 4);
                device->SetVertexShader(PlayerShadowRigidVS);
                device->SetVertexDeclaration(nullptr);
                device->SetFVF(D3DFVF_XYZ);
                device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
                device->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 8, tris, sizeof(float) * 3);
            }
        }

        bInternalDraw = false;

        return true;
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

        // Once per frame, for the scene the motion vectors were rendered for; read by temporal AA and FSR's reactive
        // mask, not by DLSS, which goes without one
        if (!bReactiveMask || !NeedsSceneResolve() || GetMode() == Mode::DLAA || OpaqueFrame == SceneFrame || MotionFrame != SceneFrame)
            return;
        if (!OpaqueRT || !OpaqueRT->mD3DTexture || !OpaqueLumaPS)
            return;

        auto device = RageDirect3DDevice9::GetRuntimeDevice();
        if (!device)
            return;

        // The fog was drawn into the scene target
        IDirect3DSurface9* sceneSurface = nullptr;
        IDirect3DTexture9* sceneTexture = nullptr;
        IDirect3DSurface9* opaqueSurface = nullptr;
        D3DSURFACE_DESC sceneDesc{};
        device->GetRenderTarget(0, &sceneSurface);
        if (sceneSurface && SUCCEEDED(sceneSurface->GetDesc(&sceneDesc)) &&
            sceneDesc.Width == static_cast<UINT>(OpaqueRT->mWidth) && sceneDesc.Height == static_cast<UINT>(OpaqueRT->mHeight))
        {
            sceneSurface->GetContainer(__uuidof(IDirect3DTexture9), reinterpret_cast<void**>(&sceneTexture));
        }
        OpaqueRT->mD3DTexture->GetSurfaceLevel(0, &opaqueSurface);

        if (sceneTexture && opaqueSurface)
        {
            bInternalDraw = true;
            {
                StateBackup backup(device);
                device->SetRenderTarget(0, opaqueSurface);
                for (DWORD i = 1; i < 4; ++i)
                    device->SetRenderTarget(i, nullptr);
                device->SetDepthStencilSurface(nullptr);
                SetFullscreenStates(device);

                device->SetTexture(0, sceneTexture);
                device->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
                device->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
                device->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
                device->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
                device->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
                device->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);

                device->SetPixelShader(OpaqueLumaPS);
                DrawFullscreen(device, static_cast<float>(OpaqueRT->mWidth), static_cast<float>(OpaqueRT->mHeight));
                device->SetTexture(0, nullptr);
            }
            bInternalDraw = false;
            OpaqueFrame = SceneFrame;
        }

        SAFE_RELEASE(opaqueSurface);
        SAFE_RELEASE(sceneTexture);
        SAFE_RELEASE(sceneSurface);
    }

    static bool IsOpaqueReady()
    {
        return bReactiveMask && OpaqueRT && OpaqueRT->mD3DTexture && OpaqueFrame == TemporalAA::SceneFrame;
    }

    // Reactive mask for FSR, on the device of post processing
    static IDirect3DTexture9* RenderReactive(IDirect3DDevice9* device, IDirect3DTexture9* scene)
    {
        if (!IsOpaqueReady() || !ReactiveRT || !ReactiveRT->mD3DTexture || !ReactivePS)
            return nullptr;

        IDirect3DSurface9* reactiveSurface = nullptr;
        ReactiveRT->mD3DTexture->GetSurfaceLevel(0, &reactiveSurface);
        if (!reactiveSurface)
            return nullptr;

        bInternalDraw = true;
        {
            StateBackup backup(device);

            // StateBackup keeps sampler 0, the mask also uses 1
            IDirect3DBaseTexture9* oldTextures[2]{};
            DWORD samplerStates[2][6]{};
            constexpr D3DSAMPLERSTATETYPE states[6] = { D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV, D3DSAMP_MINFILTER, D3DSAMP_MAGFILTER, D3DSAMP_MIPFILTER, D3DSAMP_SRGBTEXTURE };
            for (DWORD s = 0; s < 2; ++s)
            {
                device->GetTexture(s, &oldTextures[s]);
                for (DWORD i = 0; i < 6; ++i)
                    device->GetSamplerState(s, states[i], &samplerStates[s][i]);
            }

            IDirect3DBaseTexture9* textures[2] = { scene, OpaqueRT->mD3DTexture };
            for (DWORD s = 0; s < 2; ++s)
            {
                device->SetTexture(s, textures[s]);
                device->SetSamplerState(s, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
                device->SetSamplerState(s, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
                device->SetSamplerState(s, D3DSAMP_MINFILTER, D3DTEXF_POINT);
                device->SetSamplerState(s, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
                device->SetSamplerState(s, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
                device->SetSamplerState(s, D3DSAMP_SRGBTEXTURE, FALSE);
            }

            float constants[4] = { fReactiveScale, fReactiveMax, 0.0f, 0.0f };
            device->SetRenderTarget(0, reactiveSurface);
            for (DWORD i = 1; i < 4; ++i)
                device->SetRenderTarget(i, nullptr);
            device->SetDepthStencilSurface(nullptr);
            SetFullscreenStates(device);
            device->SetPixelShader(ReactivePS);
            device->SetPixelShaderConstantF(0, constants, 1);
            DrawFullscreen(device, static_cast<float>(ReactiveRT->mWidth), static_cast<float>(ReactiveRT->mHeight));

            for (DWORD s = 0; s < 2; ++s)
            {
                device->SetTexture(s, oldTextures[s]);
                for (DWORD i = 0; i < 6; ++i)
                    device->SetSamplerState(s, states[i], samplerStates[s][i]);
                SAFE_RELEASE(oldTextures[s]);
            }
        }
        bInternalDraw = false;
        reactiveSurface->Release();
        return ReactiveRT->mD3DTexture;
    }

    // ---------------------------------------------------------------------------------------------
    // Targets of the scene's size, render thread: made on first use, given back at a device reset

    static inline IDirect3DTexture9* SceneCopyTexture = nullptr;  // the scene's format: the rain draws into it, the stipple filter writes it
    static inline IDirect3DSurface9* SceneCopySurface = nullptr;
    static inline IDirect3DTexture9* RainLayerTexture = nullptr;  // what the rain changed
    static inline IDirect3DSurface9* RainLayerSurface = nullptr;
    static inline bool bSceneTargetsFailed = false;               // not tried again until the next reset

    static IDirect3DDevice9* RealDevice()
    {
        return RageDirect3DDevice9::GetRuntimeDevice();
    }

    static void ReleaseSceneTargets()
    {
        SAFE_RELEASE(SceneCopySurface);
        SAFE_RELEASE(SceneCopyTexture);
        SAFE_RELEASE(RainLayerSurface);
        SAFE_RELEASE(RainLayerTexture);
        bSceneTargetsFailed = false;
        RainFrame = 0;
    }

    static IDirect3DSurface9* GetSceneTarget(IDirect3DDevice9* device, IDirect3DTexture9*& texture, IDirect3DSurface9*& surface, UINT width, UINT height, D3DFORMAT format)
    {
        if (texture)
        {
            D3DSURFACE_DESC desc{};
            texture->GetLevelDesc(0, &desc);
            if (desc.Width == width && desc.Height == height && desc.Format == format)
                return surface;
            SAFE_RELEASE(surface);
            SAFE_RELEASE(texture);
        }
        // Not made while the device is being reset: it would be alive at the Reset
        if (bSceneTargetsFailed || rage::grcDevice::IsDeviceLost())
            return nullptr;
        if (FAILED(device->CreateTexture(width, height, 1, D3DUSAGE_RENDERTARGET, format, D3DPOOL_DEFAULT, &texture, nullptr)) || !texture ||
            FAILED(texture->GetSurfaceLevel(0, &surface)) || !surface)
        {
            SAFE_RELEASE(texture);
            bSceneTargetsFailed = true;
            return nullptr;
        }
        return surface;
    }

    static IDirect3DSurface9* GetSceneCopy(IDirect3DDevice9* device, const D3DSURFACE_DESC& scene)
    {
        return GetSceneTarget(device, SceneCopyTexture, SceneCopySurface, scene.Width, scene.Height, scene.Format);
    }

    // ---------------------------------------------------------------------------------------------
    // Rain after the resolve, render thread
    //
    // CRain::Render draws the rain, the last of the visual effects. While the resolve runs, the scene is copied and the
    // rain drawn into the copy; the difference to the scene becomes the layer, at the render size, and the scene goes
    // on without the rain. The resolve adds the layer to its result, moved back by the jitter the rain was drawn with,
    // or to the scene when it did not resolve.

    static inline SafetyHookInline shRenderRain{};
    static inline IDirect3DSurface9* RainScene = nullptr;   // the scene's target while the rain draws into the copy
    static inline D3DVIEWPORT9 RainViewport{};
    static inline uint32_t RainFrame = 0;                    // SceneFrame of the layer, 0 once it was added

    static void __fastcall RenderRain(float* rain, void* edx)
    {
        // The amount of rain comes first, nothing is drawn without it
        bool layer = rain && *rain > 0.0f && BeginRain();
        shRenderRain.unsafe_thiscall(rain);
        if (layer)
            EndRain();
    }

    static bool BeginRain()
    {
        using namespace TemporalAA;

        // Only where the resolve adds it back, once a scene
        if (!bRainLayer || !RainLayerPS || !RainCompositePS || !IsJitterActive() || MotionFrame != SceneFrame || RainFrame == SceneFrame)
            return false;
        auto device = RealDevice();
        if (!device)
            return false;

        // The camera's scene: the other phases draw into smaller targets
        IDirect3DSurface9* scene = nullptr;
        D3DSURFACE_DESC desc{};
        device->GetRenderTarget(0, &scene);
        if (!scene || FAILED(scene->GetDesc(&desc)) || desc.Width != static_cast<UINT>(HistoryWidth) || desc.Height != static_cast<UINT>(HistoryHeight))
        {
            SAFE_RELEASE(scene);
            return false;
        }

        auto copy = GetSceneCopy(device, desc);
        auto layer = GetSceneTarget(device, RainLayerTexture, RainLayerSurface, desc.Width, desc.Height, D3DFMT_A16B16G16R16F);
        if (!copy || !layer || FAILED(device->StretchRect(scene, nullptr, copy, nullptr, D3DTEXF_POINT)))
        {
            scene->Release();
            return false;
        }

        device->GetViewport(&RainViewport);
        device->SetRenderTarget(0, copy);
        device->SetViewport(&RainViewport);
        RainScene = scene;
        return true;
    }

    static void EndRain()
    {
        using namespace TemporalAA;

        auto device = RealDevice();
        auto scene = RainScene;
        RainScene = nullptr;
        device->SetRenderTarget(0, scene);
        device->SetViewport(&RainViewport);

        IDirect3DTexture9* sceneTexture = nullptr;
        scene->GetContainer(__uuidof(IDirect3DTexture9), reinterpret_cast<void**>(&sceneTexture));
        if (sceneTexture)
        {
            bInternalDraw = true;
            {
                StateBackup backup(device);
                SamplerBackup sampler1(device, 1);
                device->SetRenderTarget(0, RainLayerSurface);
                for (DWORD i = 1; i < 4; ++i)
                    device->SetRenderTarget(i, nullptr);
                device->SetDepthStencilSurface(nullptr);
                SetFullscreenStates(device);
                BindSampler(device, 0, SceneCopyTexture, D3DTEXF_POINT);
                BindSampler(device, 1, sceneTexture, D3DTEXF_POINT);
                device->SetPixelShader(RainLayerPS);
                DrawFullscreen(device, static_cast<float>(HistoryWidth), static_cast<float>(HistoryHeight));
            }
            bInternalDraw = false;
            sceneTexture->Release();
            RainFrame = SceneFrame;
        }
        else
        {
            // Nothing to take the difference to: the rain goes into the scene as the game drew it
            device->StretchRect(SceneCopySurface, nullptr, scene, nullptr, D3DTEXF_POINT);
        }
        scene->Release();
    }

    // Adds the layer to target: the resolved picture, at any size, or the scene that was not resolved
    static void AddRain(IDirect3DSurface9* target, bool resolved)
    {
        using namespace TemporalAA;

        if (RainFrame != SceneFrame || !RainLayerTexture || !target)
            return;
        RainFrame = 0;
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

        bInternalDraw = true;
        {
            StateBackup backup(device);
            device->SetRenderTarget(0, target);
            for (DWORD i = 1; i < 4; ++i)
                device->SetRenderTarget(i, nullptr);
            device->SetDepthStencilSurface(nullptr);
            SetFullscreenStates(device, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
            device->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
            device->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
            device->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
            device->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);
            device->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
            BindSampler(device, 0, RainLayerTexture, resolved ? D3DTEXF_LINEAR : D3DTEXF_POINT);
            device->SetPixelShader(RainCompositePS);
            device->SetPixelShaderConstantF(0, offset, 1);
            DrawFullscreen(device, static_cast<float>(desc.Width), static_cast<float>(desc.Height));
        }
        bInternalDraw = false;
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

        if (!scene || !filter || StippleFrame == SceneFrame)
            return nullptr;
        auto device = RealDevice();
        // GBUFFER_2.w marks the stippled pixels, which the filter keeps to with Definition on (c223.z)
        auto gbuffer2 = rage::grcTextureFactoryPC::GetRTByName("_DEFERRED_GBUFFER_2_");
        if (!device || !gbuffer2 || !gbuffer2->mD3DTexture)
            return nullptr;

        IDirect3DSurface9* sceneSurface = nullptr;
        D3DSURFACE_DESC desc{};
        if (FAILED(scene->GetSurfaceLevel(0, &sceneSurface)) || !sceneSurface || FAILED(sceneSurface->GetDesc(&desc)))
        {
            SAFE_RELEASE(sceneSurface);
            return nullptr;
        }
        auto copy = GetSceneCopy(device, desc);
        if (!copy)
        {
            sceneSurface->Release();
            return nullptr;
        }

        auto width = static_cast<float>(desc.Width);
        auto height = static_cast<float>(desc.Height);
        float texelSize[4] = { 1.0f / width, 1.0f / height, width, height };   // TexelSize, c76
        float oldTexelSize[4]{};
        device->GetPixelShaderConstantF(76, oldTexelSize, 1);

        bInternalDraw = true;
        {
            StateBackup backup(device);
            SamplerBackup sampler2(device, 2);
            device->SetRenderTarget(0, copy);
            for (DWORD i = 1; i < 4; ++i)
                device->SetRenderTarget(i, nullptr);
            device->SetDepthStencilSurface(nullptr);
            SetFullscreenStates(device);
            BindSampler(device, 0, gbuffer2->mD3DTexture, D3DTEXF_POINT);
            // The filter reads its neighbours half a texel off, two texels at once
            BindSampler(device, 2, scene, D3DTEXF_LINEAR);
            device->SetPixelShader(filter);
            device->SetPixelShaderConstantF(76, texelSize, 1);
            DrawFullscreen(device, width, height);
            device->SetPixelShaderConstantF(76, oldTexelSize, 1);
        }
        bInternalDraw = false;

        sceneSurface->Release();
        StippleFrame = SceneFrame;
        return SceneCopyTexture;
    }

    // The filtered copy into the scene, for a scene nothing resolved
    static void KeepStipple(IDirect3DTexture9* scene)
    {
        auto device = RealDevice();
        IDirect3DSurface9* sceneSurface = nullptr;
        if (!device || !scene || !SceneCopySurface || FAILED(scene->GetSurfaceLevel(0, &sceneSurface)) || !sceneSurface)
            return;
        device->StretchRect(SceneCopySurface, nullptr, sceneSurface, nullptr, D3DTEXF_POINT);
        sceneSurface->Release();
    }

    // ---------------------------------------------------------------------------------------------
    // Steady depth, render thread, right after the fog pass
    //
    // The logarithmic depth of _DEFERRED_GBUFFER_3_, on edges blended with its reprojected history clamped to the
    // neighbourhood, so it holds still where the jitter flips it between two surfaces. The coronas test their
    // occlusion against it at a dozen points around their centre, which made the partly hidden ones flicker; depth of
    // field and sun shafts read it after the resolve.

    static inline SafetyHookInline shRenderCoronas{};
    static inline uint32_t SteadyIndex = 0;
    static inline uint32_t SteadyFrame = 0;     // SceneFrame of SteadyDepthRT[SteadyIndex]

    static void StabilizeDepth()
    {
        using namespace TemporalAA;

        if (!bSteadyDepth || !SteadyDepthPS || !IsJitterActive() || SteadyFrame == SceneFrame || MotionFrame != SceneFrame || !CurrentCamera.Valid)
            return;
        if (!SteadyDepthRT[0] || !SteadyDepthRT[0]->mD3DTexture || !SteadyDepthRT[1] || !SteadyDepthRT[1]->mD3DTexture || !MotionRT || !MotionRT->mD3DTexture)
            return;
        auto device = RealDevice();
        auto depthRT = rage::grcTextureFactoryPC::GetRTByName("_DEFERRED_GBUFFER_3_");
        if (!device || !depthRT || !depthRT->mD3DTexture || CurrentCamera.Near <= 0.0f || CurrentCamera.Far <= CurrentCamera.Near)
            return;

        auto previousIndex = SteadyIndex;
        auto currentIndex = SteadyIndex ^ 1u;
        IDirect3DSurface9* surface = nullptr;
        SteadyDepthRT[currentIndex]->mD3DTexture->GetSurfaceLevel(0, &surface);
        if (!surface)
            return;

        bool historyValid = SteadyFrame != 0 && SteadyFrame + 1 == SceneFrame && PreviousCamera.Valid && !IsCameraCut();
        auto width = static_cast<float>(HistoryWidth);
        auto height = static_cast<float>(HistoryHeight);
        // A neighbourhood more than 2% of the distance deep is an edge
        auto edge = std::log2(1.02f) / std::log2(CurrentCamera.Far / CurrentCamera.Near);
        float constants[3 * 4] =
        {
            1.0f / width, 1.0f / height, width, height,
            0.1f, 0.5f, 0.25f, historyValid ? 1.0f : 0.0f,
            edge, 0.0f, 0.0f, 0.0f,
        };

        bInternalDraw = true;
        {
            StateBackup backup(device);
            SamplerBackup sampler1(device, 1);
            SamplerBackup sampler2(device, 2);
            device->SetRenderTarget(0, surface);
            for (DWORD i = 1; i < 4; ++i)
                device->SetRenderTarget(i, nullptr);
            device->SetDepthStencilSurface(nullptr);
            SetFullscreenStates(device);
            BindSampler(device, 0, depthRT->mD3DTexture, D3DTEXF_POINT);
            BindSampler(device, 1, SteadyDepthRT[previousIndex]->mD3DTexture, D3DTEXF_POINT);
            BindSampler(device, 2, MotionRT->mD3DTexture, D3DTEXF_POINT);
            device->SetPixelShader(SteadyDepthPS);
            device->SetPixelShaderConstantF(0, constants, 3);
            DrawFullscreen(device, width, height);
        }
        bInternalDraw = false;
        surface->Release();

        SteadyIndex = currentIndex;
        SteadyFrame = SceneFrame;
    }

    static IDirect3DTexture9* GetSteadyDepth()
    {
        auto rt = SteadyDepthRT[SteadyIndex];
        return SteadyFrame != 0 && SteadyFrame == TemporalAA::SceneFrame && rt ? rt->mD3DTexture : nullptr;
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
            Upscaler::SetRayTracingFrame({}, 0.0f, false);
        if (Upscaler::NotifyRayTracingEvaluated)
            Upscaler::NotifyRayTracingEvaluated(false, TemporalAA::SceneFrame);
        PublishedRT = false;
        HistoryFrame = 0;
        UpscalerFrame = 0;
    }

    static inline uint32_t UpscalerFrame = 0;             // Last successful helper evaluation
    static inline uint32_t UpscaleTried = 0;              // Last scene submitted to the helper
    static inline LARGE_INTEGER UpscalerTime{};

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
            frame.JitterY, frame.CameraNear, frame.CameraFar, frame.CameraFovY, int(frame.Reset), frame.Sharpness, RenderScale::GetScale());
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

        LARGE_INTEGER now, frequency;
        QueryPerformanceCounter(&now);
        QueryPerformanceFrequency(&frequency);
        auto frameTime = UpscalerTime.QuadPart ? static_cast<float>(static_cast<double>(now.QuadPart - UpscalerTime.QuadPart) * 1000.0 / static_cast<double>(frequency.QuadPart)) : 16.6f;
        UpscalerTime = now;

        const bool native = backend == Upscaler::Backend::Native;
        Upscaler::Frame frame;
        frame.Color = scene;
        frame.Depth = DepthRT->mD3DTexture;
        frame.Motion = MotionRT->mD3DTexture;
        frame.Output = output;
        frame.Width = static_cast<uint32_t>(HistoryWidth);
        frame.Height = static_cast<uint32_t>(HistoryHeight);
        frame.OutputWidth = native ? frame.Width : RenderScale::GetDisplayWidth();
        frame.OutputHeight = native ? frame.Height : RenderScale::GetDisplayHeight();
        // Dynamic resolution: the inputs are shared at the max render size, this frame at HistoryWidth/Height
        static auto enhanced = FusionFixSettings.GetRef("PREF_UPSCALER_INPUTS");
        frame.EnhancedInputs = !native && enhanced && enhanced->get() != 0;
        frame.DynamicResolution = backend == Upscaler::Backend::FSR && RenderScale::IsDynamic();
        frame.MaxWidth = RenderScale::GetMaxRenderWidth();
        frame.MaxHeight = RenderScale::GetMaxRenderHeight();
        frame.JitterX = CurrentCamera.JitterPixels[0];
        frame.JitterY = CurrentCamera.JitterPixels[1];
        frame.CameraNear = CurrentCamera.Near;
        frame.CameraFar = CurrentCamera.Far;
        frame.CameraFovY = CurrentCamera.FovY;
        frame.FrameTimeMs = std::clamp(frameTime, 1.0f, 200.0f);
        const float renderScale = RenderScale::GetScale();
        const int profile = renderScale >= 0.62f ? 0 : (renderScale >= 0.54f ? 1 : 2);
        frame.Sharpness = backend == Upscaler::Backend::FSR ? sharpnessByScale[profile] : 0.0f;
        if (frame.DynamicResolution)
        {
            // Interpolate between profile anchors to avoid sharpening jumps at scale changes.
            const float lo = std::clamp((renderScale - 0.5f) / (1.0f / 1.7f - 0.5f), 0.0f, 1.0f);
            const float hi = std::clamp((renderScale - 1.0f / 1.7f) / (1.0f / 1.5f - 1.0f / 1.7f), 0.0f, 1.0f);
            const float balanced = sharpnessByScale[2] + lo * (sharpnessByScale[1] - sharpnessByScale[2]);
            frame.Sharpness = balanced + hi * (sharpnessByScale[0] - balanced);
        }
        frame.DLSSPreset = static_cast<uint32_t>(nDLSSPreset);
        frame.Reset = !(UpscalerFrame != 0 && UpscalerFrame + 1 == SceneFrame && PreviousCamera.Valid && !IsCameraCut());

        // The camera in world space: rows of the inverse view, which looks along -z
        frame.FrameGeneration = !native && FrameGeneration::IsEnabled();
        frame.HighDynamicRange = HDROutput::IsActive();
        frame.HudLess = FrameGeneration::UsesHudLess();
        frame.AsyncGeneration = FrameGeneration::UsesAsyncCompute();
        frame.PresentWindow = native ? nullptr : FrameGeneration::HelperPresentWindow();
        frame.HelperPresent = frame.PresentWindow != nullptr;
        frame.AmdPacing = FrameGeneration::UsesAmdPacing();
        auto world = CurrentCamera.View.Inverse();
        auto normalized = [&](int row, float sign, float (&out)[3])
        {
            auto length = std::sqrt(world.m[row][0] * world.m[row][0] + world.m[row][1] * world.m[row][1] + world.m[row][2] * world.m[row][2]);
            for (int i = 0; i < 3; ++i)
                out[i] = length > 0.0 ? static_cast<float>(sign * world.m[row][i] / length) : 0.0f;
        };
        normalized(0, 1.0f, frame.CameraRight);
        normalized(1, 1.0f, frame.CameraUp);
        normalized(2, -1.0f, frame.CameraForward);
        for (int i = 0; i < 3; ++i)
            frame.CameraPosition[i] = static_cast<float>(world.m[3][i]);

        // Feed DXR reflections into the upscaler helper when enabled
        Upscaler::RayTracingTargets rtTargets{};
        const bool wantRt = Upscaler::QueryRayTracingTargets && Upscaler::QueryRayTracingTargets(rtTargets) &&
            rtTargets.Enabled && rtTargets.Normal && rtTargets.Specular && rtTargets.Reflection;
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
            const auto invVp = (relativeView * CurrentCamera.ProjectionNoJitter).Inverse();
            const auto& prevVp = PreviousCamera.Valid ? PreviousCamera.ViewProjectionNoJitter : CurrentCamera.ViewProjectionNoJitter;
            // Fold the current eye into the previous projection in double precision.
            auto toWorld = TemporalMath::Matrix::Identity();
            for (int axis = 0; axis < 3; ++axis)
                toWorld.m[3][axis] = world.m[3][axis];
            const auto relativeToPrevious = toWorld * prevVp;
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
            rtInput.Jitter[0] = CurrentCamera.JitterPixels[0];
            rtInput.Jitter[1] = CurrentCamera.JitterPixels[1];
            rtInput.PreviousJitter[0] = PreviousCamera.Valid ? PreviousCamera.JitterPixels[0] : CurrentCamera.JitterPixels[0];
            rtInput.PreviousJitter[1] = PreviousCamera.Valid ? PreviousCamera.JitterPixels[1] : CurrentCamera.JitterPixels[1];
            for (int i = 0; i < 3; ++i)
            {
                rtInput.SunDirection[i] = rtTargets.SunDirection[i];
                rtInput.SunColor[i] = rtTargets.SunColor[i];
                rtInput.SkyZenithColor[i] = rtTargets.SkyZenithColor[i];
                rtInput.SkyHorizonColor[i] = rtTargets.SkyHorizonColor[i];
                rtInput.AmbientColor[i] = rtTargets.AmbientColor[i];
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
            static uint32_t previousSceneView = 0;
            const uint32_t sceneView = rtInput.Fx.Debug >= RayTracingSceneProtocol::SceneView ? rtInput.Fx.Debug : 0u;
            rtInput.MaxRayDistance = sceneView ? (std::max)(rtTargets.SceneRadius, 1600.0f) : (std::min)(rtTargets.SceneRadius, 200.0f);
            if (sceneView != previousSceneView) frame.Reset = true;
            previousSceneView = sceneView;
            rtInput.Flags = RayTracingSceneProtocol::ReflectionFlags::Enabled | rtTargets.FeatureFlags;
            rtInput.TargetMs = RenderScale::RayTargetMs((rtInput.Flags & RayTracingSceneProtocol::ReflectionFlags::Budget) != 0);
            rtInput.EffectPressure = RenderScale::EffectPressure();
            rtInput.FogDensity = rtTargets.FogDensity;
            rtInput.FogLightDensity = rtTargets.FogLightDensity;
            frame.EnableWater = rtTargets.WaterFlags != 0;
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
                auto weatherProps = [](CWeather::eWeatherType w, float& cloud, float& fog) {
                    switch (w)
                    {
                        case CWeather::EXTRASUNNY:  cloud = 0.08f; fog = 0.0004f; break;
                        case CWeather::SUNNY:       cloud = 0.22f; fog = 0.0007f; break;
                        case CWeather::SUNNY_WINDY: cloud = 0.30f; fog = 0.0008f; break;
                        case CWeather::CLOUDY:      cloud = 0.72f; fog = 0.0014f; break;
                        case CWeather::RAIN:        cloud = 0.90f; fog = 0.0026f; break;
                        case CWeather::DRIZZLE:     cloud = 0.80f; fog = 0.0022f; break;
                        case CWeather::FOGGY:       cloud = 0.65f; fog = 0.0065f; break;
                        case CWeather::LIGHTNING:   cloud = 0.96f; fog = 0.0032f; break;
                        default:                    cloud = 0.25f; fog = 0.0008f; break;
                    }
                };
                float wCloud = 0.25f, wFog = 0.0008f;
                if (CWeather::OldWeatherType && CWeather::NewWeatherType && CWeather::InterpolationValue)
                {
                    float c0 = 0.25f, f0 = 0.0008f, c1 = 0.25f, f1 = 0.0008f;
                    weatherProps(*CWeather::OldWeatherType, c0, f0);
                    weatherProps(*CWeather::NewWeatherType, c1, f1);
                    const float t = std::clamp(*CWeather::InterpolationValue, 0.0f, 1.0f);
                    wCloud = c0 + (c1 - c0) * t;
                    wFog = f0 + (f1 - f0) * t;
                }
                if (rtInput.Wetness <= 0.001f && rainNow > 0.01f)
                    rtInput.Wetness = rainNow;
                if (rtInput.CloudCover <= 0.001f)
                    rtInput.CloudCover = wCloud;
                if (sceneView == 21u || sceneView == 22u)
                {
                    // Independent shading replaces the host fog pass. Its local
                    // light volume only covers the first 96 m of a camera ray.
                    static auto volume = FusionFixSettings.GetRef("PREF_VOLUMETRICFOG");
                    auto& heightFog = rtInput.HeightFog;
                    if (volume && volume->get() && CTimeCycleExt::GetVolFogDensity() > 0.f)
                    {
                        // The original shader uses exp2 for both the height
                        // integral and extinction, with an unscaled divisor.
                        constexpr float ln2 = 0.69314718f;
                        heightFog[0] = CTimeCycleExt::GetVolFogDensity()*ln2*ln2;
                        heightFog[1] = (std::max)(0.0000001f,CTimeCycleExt::GetVolFogHeightFalloff())*ln2;
                        heightFog[2] = (std::max)(0.001f,CTimeCycleExt::GetVolFogPower());
                        heightFog[3] = std::clamp(CTimeCycleExt::GetVolFogAltitudeTweak(),0.f,1.f);
                    }
                    else
                    {
                        heightFog[0] = (std::max)(wFog,rtTargets.SceneFogDensity);
                        heightFog[2] = heightFog[3] = 1.f;
                    }
                }
                if (rtInput.FogDensity <= 0.0f && wFog > 0.0f)
                    rtInput.FogDensity = wFog;
                if (rtInput.FogLightDensity <= 0.0f && wFog > 0.0f)
                    rtInput.FogLightDensity = std::clamp(wFog * (1.4f + 1.6f * rainNow), 0.0006f, 0.012f);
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
            D3DSURFACE_DESC material{};
            // Paint-specific lighting reuse and environment validation also need the receiver category.
            if (rtTargets.MaterialId &&
                SUCCEEDED(rtTargets.MaterialId->GetLevelDesc(0, &material)) && material.Format == D3DFMT_R16F &&
                material.Width == frame.Width && material.Height == frame.Height)
                frame.RtMaterial = rtTargets.MaterialId;
            D3DSURFACE_DESC diffuse{};
            if ((rtInput.Flags & RayTracingSceneProtocol::ReflectionFlags::Lighting) &&
                rtTargets.Diffuse && SUCCEEDED(rtTargets.Diffuse->GetLevelDesc(0, &diffuse)) &&
                diffuse.Width == frame.Width && diffuse.Height == frame.Height && diffuse.Format == D3DFMT_A8R8G8B8)
            {
                rtInput.Flags |= RayTracingSceneProtocol::ReflectionFlags::HasDiffuse;
                frame.RtDiffuse = rtTargets.Diffuse;
            }
            D3DSURFACE_DESC hudDesc{};
            if (rtTargets.HudOverlay && SUCCEEDED(rtTargets.HudOverlay->GetLevelDesc(0, &hudDesc)) &&
                hudDesc.Width == frame.Width && hudDesc.Height == frame.Height && hudDesc.Format == D3DFMT_A8R8G8B8)
            {
                frame.RtHudOverlay = rtTargets.HudOverlay;
            }
            D3DSURFACE_DESC glassScene{};
            if (rtTargets.GlassSceneColor && SUCCEEDED(rtTargets.GlassSceneColor->GetLevelDesc(0, &glassScene)) &&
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
                frame.RtIndependentCamera = Upscaler::SetRayTracingFrame(rtInput, rtTargets.SceneRadius, frame.RtWater != nullptr);
                frame.RtBackground = frame.RtIndependentCamera && rtTargets.HasBackground;
                if (frame.RtIndependentCamera && rtTargets.DecalLayer &&
                    SUCCEEDED(rtTargets.DecalLayer->GetLevelDesc(0,&diffuse)) &&
                    diffuse.Width == frame.Width && diffuse.Height == frame.Height && diffuse.Format == D3DFMT_A8R8G8B8)
                    frame.RtDecalLayer = rtTargets.DecalLayer;
                if (frame.RtIndependentCamera && rtTargets.CoverageLayer &&
                    SUCCEEDED(rtTargets.CoverageLayer->GetLevelDesc(0,&diffuse)) &&
                    diffuse.Width == frame.Width && diffuse.Height == frame.Height && diffuse.Format == D3DFMT_A8R8G8B8)
                    frame.RtCoverageLayer = rtTargets.CoverageLayer;
                if (frame.RtIndependentCamera && rtTargets.EffectLayer &&
                    SUCCEEDED(rtTargets.EffectLayer->GetLevelDesc(0,&glassScene)) &&
                    glassScene.Width == frame.Width && glassScene.Height == frame.Height &&
                    glassScene.Format == D3DFMT_A16B16G16R16F)
                    frame.RtEffectLayer = rtTargets.EffectLayer;
                PublishedRT = true;
            }

            frame.RtNormal = rtTargets.Normal;
            frame.RtSpecular = rtTargets.Specular;
            frame.RtReflection = rtTargets.Reflection;
            frame.CopyReflections = (rtInput.Flags & RayTracingSceneProtocol::ReflectionFlags::Reflections) != 0;
            frame.RtChangesColor = (rtInput.Flags & RayTracingSceneProtocol::ReflectionFlags::Lighting) || (rtInput.Water && frame.RtWater) || sceneView;
            frame.RtGlassReflection = rtTargets.GlassReflection;
            frame.RtSsr = rtTargets.Ssr;
            frame.RtEnvironment = rtTargets.Environment;
            std::memcpy(frame.EnvironmentView, rtTargets.EnvironmentView, sizeof(frame.EnvironmentView));
        }
        else
        {
            if (PublishedRT) ClearRayTracing();
            if (native) return false;
        }

        // FSR ignores the host reactive mask when the camera supplies its
        // own depth and motion. Retain the normal fallback on resets, cold
        // starts, dropped acknowledgements and view or settings changes.
        const bool cameraHistory=frame.RtIndependentCamera && !frame.Reset &&
            backend==Upscaler::Backend::FSR && Upscaler::ReducedRasterReady &&
            Upscaler::ReducedRasterReady(SceneFrame,Upscaler::RayReflectionView.load(),
                RayTracingSceneProtocol::RasterDisable::SkipScreen);
        if (Upscaler::Profile)
            Upscaler::Profile(device, Upscaler::ProfilePart::Reactive, true);
        frame.Reactive = backend != Upscaler::Backend::DLSS && !cameraHistory && !(native && frame.RtIndependentCamera) ?
            RenderReactive(device, scene) : nullptr;
        if (Upscaler::Profile)
            Upscaler::Profile(device, Upscaler::ProfilePart::Reactive, false);
        if (Upscaler::Profile)
            Upscaler::Profile(device, Upscaler::ProfilePart::Upscale, true);
        bool evaluated = Upscaler::Evaluate(backend, frame);
        if (Upscaler::Profile)
            Upscaler::Profile(device, Upscaler::ProfilePart::Upscale, false);
        if (wantRt && Upscaler::NotifyRayTracingEvaluated)
            Upscaler::NotifyRayTracingEvaluated(evaluated, SceneFrame);
        if (!evaluated)
            return false;

        if (native && frame.Reset) HistoryFrame = 0;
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
    // Resolve, called by PostFX on the HDR scene before any other post processing. Writes the result
    // into output (texture and its surface) and returns true, or leaves it untouched. The rain goes into whichever
    // the caller shows.

    static bool Resolve(IDirect3DDevice9* device, IDirect3DTexture9* scene, IDirect3DTexture9* outputTexture, IDirect3DSurface9* output)
    {
        if (ResolveScene(device, scene, outputTexture, output))
        {
            AddRain(output, true);
            return true;
        }
        // With an in-place request the caller can retry with a separate target.
        if (outputTexture == scene)
            return false;

        IDirect3DSurface9* sceneSurface = nullptr;
        if (RainFrame == TemporalAA::SceneFrame && scene && SUCCEEDED(scene->GetSurfaceLevel(0, &sceneSurface)))
            AddRain(sceneSurface, false);
        SAFE_RELEASE(sceneSurface);
        return false;
    }

private:
    static bool ResolveScene(IDirect3DDevice9* device, IDirect3DTexture9* scene, IDirect3DTexture9* outputTexture, IDirect3DSurface9* output)
    {
        using namespace TemporalAA;

        if (!MotionReady() || !scene || !output || !CurrentCamera.Valid || MotionFrame != SceneFrame)
            return false;

        // Once a scene: a second call after a failed one, into a target of the caller's, goes to temporal AA
        auto mode = GetMode();
        if ((mode == Mode::DLAA || mode == Mode::FSR) && UpscaleTried != SceneFrame)
        {
            UpscaleTried = SceneFrame;
            auto backend = mode == Mode::DLAA ? Upscaler::Backend::DLSS : Upscaler::Backend::FSR;
            if (outputTexture && EvaluateHelper(device, backend, scene, outputTexture))
            {
                // The TAA history did not follow these frames
                HistoryFrame = 0;
                ResolveFrame = SceneFrame;
                ResolvePresent = PresentFrame.load();
                return true;
            }
        }
        if (NativeRayTracing && (mode == Mode::Off || mode == Mode::TAA) && UpscaleTried != SceneFrame)
        {
            // TAA consumes the lit scene and writes its own output and history.
            // Avoid submitting DXR twice if the caller retries with a separate target.
            if (mode == Mode::TAA && outputTexture == scene) return false;
            UpscaleTried = SceneFrame;
            auto destination = mode == Mode::TAA ? scene : outputTexture;
            const bool previouslyLit = UpscalerFrame != 0 && UpscalerFrame + 1 == SceneFrame;
            const bool ready = destination && EvaluateHelper(device, Upscaler::Backend::Native, scene, destination);
            if (!ready)
            {
                if (previouslyLit) HistoryFrame = 0;
                UpscalerFrame = 0;
            }
            if (mode == Mode::Off)
            {
                HistoryFrame = 0;
                if (ready) ResolveFrame = SceneFrame;
                return ready;
            }
        }
        else
            UpscalerFrame = 0;
        if (mode == Mode::Off) return false;

        // TAA resolves at the render size only, the post processing stretches the scene instead; nor into the scene
        // it reads, which the helper can write after copying its inputs
        if (!LocalResolveReady() || RenderScale::IsActive() || outputTexture == scene)
            return false;

        auto previousIndex = HistoryIndex;
        auto currentIndex = HistoryIndex ^ 1u;

        IDirect3DSurface9* historySurface = nullptr;
        HistoryRT[currentIndex]->mD3DTexture->GetSurfaceLevel(0, &historySurface);
        if (!historySurface)
            return false;

        // A resolution change recreates the targets, which resets HistoryFrame
        bool historyValid = HistoryFrame != 0 && HistoryFrame + 1 == SceneFrame && PreviousCamera.Valid && !IsCameraCut();

        auto width = static_cast<float>(HistoryWidth);
        auto height = static_cast<float>(HistoryHeight);
        auto reactive = IsOpaqueReady();
        float constants[4 * 4] =
        {
            1.0f / width, 1.0f / height, width, height,
            CurrentCamera.JitterPixels[0], CurrentCamera.JitterPixels[1], historyValid ? 1.0f : 0.0f, fVarianceClipGamma,
            fCurrentWeightMin, fCurrentWeightMax, fCurrentWeightPerPixel, fLumaWeight,
            fReactiveScale, fReactiveMax, reactive ? 1.0f : 0.0f, 0.0f,
        };

        bInternalDraw = true;
        {
            // Draws with its own quad: it runs inside a draw of the game's post processing, whose vertex shader
            // depends on the pass
            StateBackup backup(device);

            // StateBackup keeps sampler 0, the resolve also uses 1-4
            constexpr DWORD Samplers = 5;
            IDirect3DBaseTexture9* oldTextures[Samplers]{};
            DWORD samplerStates[Samplers][6]{};
            constexpr D3DSAMPLERSTATETYPE states[6] = { D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV, D3DSAMP_MINFILTER, D3DSAMP_MAGFILTER, D3DSAMP_MIPFILTER, D3DSAMP_SRGBTEXTURE };
            for (DWORD s = 0; s < Samplers; ++s)
            {
                device->GetTexture(s, &oldTextures[s]);
                for (DWORD i = 0; i < 6; ++i)
                    device->GetSamplerState(s, states[i], &samplerStates[s][i]);
            }

            auto setSampler = [&](DWORD s, IDirect3DBaseTexture9* texture, D3DTEXTUREFILTERTYPE filter)
            {
                device->SetTexture(s, texture);
                device->SetSamplerState(s, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
                device->SetSamplerState(s, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
                device->SetSamplerState(s, D3DSAMP_MINFILTER, filter);
                device->SetSamplerState(s, D3DSAMP_MAGFILTER, filter);
                device->SetSamplerState(s, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
                device->SetSamplerState(s, D3DSAMP_SRGBTEXTURE, FALSE);
            };

            setSampler(0, scene, D3DTEXF_POINT);
            setSampler(1, HistoryRT[previousIndex]->mD3DTexture, D3DTEXF_LINEAR);
            setSampler(2, MotionRT->mD3DTexture, D3DTEXF_POINT);
            setSampler(3, DepthRT->mD3DTexture, D3DTEXF_POINT);
            setSampler(4, reactive ? OpaqueRT->mD3DTexture : nullptr, D3DTEXF_POINT);

            device->SetRenderTarget(0, output);
            device->SetRenderTarget(1, historySurface);
            device->SetRenderTarget(2, nullptr);
            device->SetRenderTarget(3, nullptr);
            device->SetDepthStencilSurface(nullptr);
            SetFullscreenStates(device);
            device->SetPixelShader(ResolvePS);
            device->SetPixelShaderConstantF(0, constants, 4);
            DrawFullscreen(device, width, height);

            for (DWORD s = 0; s < Samplers; ++s)
            {
                device->SetTexture(s, oldTextures[s]);
                for (DWORD i = 0; i < 6; ++i)
                    device->SetSamplerState(s, states[i], samplerStates[s][i]);
                SAFE_RELEASE(oldTextures[s]);
            }
        }
        bInternalDraw = false;
        historySurface->Release();

        HistoryIndex = currentIndex;
        HistoryFrame = SceneFrame;
        ResolveFrame = SceneFrame;
        ResolvePresent = PresentFrame.load();
        return true;
    }

public:
    static bool IsCameraCut()
    {
        using namespace TemporalAA;

        auto currentInverse = CurrentCamera.View.Inverse();
        auto previousInverse = PreviousCamera.View.Inverse();
        auto dx = currentInverse.m[3][0] - previousInverse.m[3][0];
        auto dy = currentInverse.m[3][1] - previousInverse.m[3][1];
        auto dz = currentInverse.m[3][2] - previousInverse.m[3][2];
        if (dx * dx + dy * dy + dz * dz > fCameraCutDistance * fCameraCutDistance)
            return true;

        // forward vectors more than ~60 degrees apart
        auto dot = currentInverse.m[2][0] * previousInverse.m[2][0] + currentInverse.m[2][1] * previousInverse.m[2][1] + currentInverse.m[2][2] * previousInverse.m[2][2];
        return dot < 0.5;
    }

    // At startup and on Ctrl+Shift+F10 (IniReload): each of these is looked at every frame; the ones that decide which
    // targets are made are read at startup alone.
    static void ReadSettings(CIniReader& iniReader)
    {
        nJitterPhases = std::clamp(iniReader.ReadInteger("ANTIALIASING", "JitterPhases", 8), 2, 128);
        fCurrentWeightMin = std::clamp(iniReader.ReadFloat("ANTIALIASING", "CurrentFrameWeightMin", 0.08f), 0.01f, 1.0f);
        fCurrentWeightMax = std::clamp(iniReader.ReadFloat("ANTIALIASING", "CurrentFrameWeightMax", 0.2f), fCurrentWeightMin, 1.0f);
        fCurrentWeightPerPixel = std::max(iniReader.ReadFloat("ANTIALIASING", "CurrentFrameWeightPerPixelOfMotion", 0.1f), 0.0f);
        fVarianceClipGamma = std::clamp(iniReader.ReadFloat("ANTIALIASING", "VarianceClipGamma", 1.25f), 0.5f, 4.0f);
        fLumaWeight = std::clamp(iniReader.ReadFloat("ANTIALIASING", "LumaWeight", 1.0f), 0.0f, 16.0f);
        fObjectDepthBias = std::clamp(iniReader.ReadFloat("ANTIALIASING", "ObjectDepthBias", 0.00002f), 0.0f, 0.01f);
        bObjectMotionVectors = iniReader.ReadInteger("ANTIALIASING", "ObjectMotionVectors", 1) != 0;
        fCameraCutDistance = std::max(iniReader.ReadFloat("ANTIALIASING", "CameraCutDistance", 25.0f), 1.0f);
        nDLSSPreset = std::clamp(iniReader.ReadInteger("ANTIALIASING", "DLSSPreset", 0), 0, 15);
        fFSRSharpness = std::clamp(iniReader.ReadFloat("ANTIALIASING", "FSRSharpness", 0.0f), 0.0f, 1.0f);
        const char* names[] = { "FSRSharpnessQuality", "FSRSharpnessBalanced", "FSRSharpnessPerformance" };
        for (size_t i = 0; i < std::size(names); ++i)
        {
            const float value = iniReader.ReadFloat("ANTIALIASING", names[i], -1.0f);
            sharpnessByScale[i] = value < 0.0f ? fFSRSharpness : std::clamp(value, 0.0f, 1.0f);
        }
        fReactiveScale = std::clamp(iniReader.ReadFloat("ANTIALIASING", "ReactiveMaskScale", 2.0f), 0.0f, 64.0f);
        fReactiveMax = std::clamp(iniReader.ReadFloat("ANTIALIASING", "ReactiveMaskMaximum", 0.75f), 0.0f, 1.0f);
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
                ReleaseSceneTargets();
            };

            CRenderPhaseDeferredLighting_SceneToGBuffer::OnBuildRenderList() += []()
            {
                bBuildingSceneList = IsCameraScene();
                if (bBuildingSceneList)
                    Append(CTemporalDC::Type::SceneBegin);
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

    bool IsMotionVectorsReady()
    {
        return Temporal::MotionFrame == SceneFrame && Temporal::MotionRT;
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
                d, draw.Bones >= 0 ? "skinned " : "", rows ? "rows" : "cols", m[0], m[1], m[2], m[4], m[5], m[6], m[8], m[9], m[10],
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
        return Temporal::MotionRT ? Temporal::MotionRT->mD3DTexture : nullptr;
    }

    bool HistoryValid()
    {
        return Temporal::HistoryFrame != 0;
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
    void ResizeResources(uint32_t width, uint32_t height)
    {
        Temporal::ReleaseResources(true);
        Temporal::CreateResources(width, height);
    }

    void ReleaseResources()
    {
        Temporal::ReleaseResources();
    }

    bool Resolve(IDirect3DDevice9* device, IDirect3DTexture9* scene, IDirect3DTexture9* outputTexture, IDirect3DSurface9* output)
    {
        return Temporal::Resolve(device, scene, outputTexture, output);
    }

    // The scene of this frame went through the local resolve or the helper
    bool IsSceneResolved()
    {
        return SceneFrame != 0 && Temporal::ResolveFrame == SceneFrame;
    }

    // PostFX's stipple filter on the scene at the render size, right before the resolve; false if it did not run
    // The filtered scene for the resolve to read, or null if the filter did not run
    IDirect3DTexture9* FilterStipple(IDirect3DTexture9* scene, IDirect3DPixelShader9* filter)
    {
        return Temporal::FilterStipple(scene, filter);
    }

    // When nothing resolved the scene: the filtered copy goes into it
    void KeepStipple(IDirect3DTexture9* scene)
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
