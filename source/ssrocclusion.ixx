module;

#include <common.hxx>
#include <raytracing_scene_protocol.hpp>
#include <algorithm>

export module ssrocclusion;

import common;
import comvars;
import inireload;
import postfxresources;

// SSR Occlusion: the sun's and the ambient passes multiply the reflection by the G-buffer's occlusion, right for the
// game's sky-only parabolic map, but where SSR found the scene the occluder is already in the reflection and it was
// darkened twice (shaders/patches/world_ssr_occlusion.patch).
// There the occlusion fades out by SSR's weight. c155.x = strength (0 = as the game), set as the lighting begins.
// Tuning: hidden [LIGHTING] SSROcclusionStrength, read again on Ctrl+Shift+F10.
class SSROcclusion
{
    static inline float fStrength = 1.0f;

    static void ReadIni(CIniReader& iniReader)
    {
        fStrength = std::clamp(iniReader.ReadFloat("LIGHTING", "SSROcclusionStrength", 1.0f), 0.0f, 1.0f);
    }

    static void SetConstants()
    {
        auto pDevice = rage::grcDevice::GetD3DDevice();
        if (!pDevice)
            return;
        const float params[4] = { fStrength, PostFxResource::kSceneReflectionFloor,
            RayTracingSceneProtocol::WallGlossEnd, 1.f / RayTracingSceneProtocol::WallFadeWidth };
        pDevice->SetPixelShaderConstantF(155, params, 1);
    }

public:
    SSROcclusion()
    {
        FusionFix::onInitEventAsync() += []()
        {
            CIniReader iniReader("");
            ReadIni(iniReader);
            IniReload::Add(ReadIni);
        };

        FusionFix::onGameInitEvent() += []()
        {
            CRenderPhaseDeferredLighting_LightsToScreen::OnBuildRenderList() += []()
            {
                auto cb = new T_CB_Generic_NoArgs(SetConstants);
                if (cb)
                    cb->Append();
            };
        };
    }
} SSROcclusion;
