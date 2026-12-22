#pragma once

#include <array>
#include <cwchar>
#include "d3d9_raster.hpp"
#include "renderer/scene.hpp"

// GTA IV shared-memory transport. Other producers submit RenderScene::Packet directly.
namespace RayTracingSceneProtocol
{
    using namespace RenderScene;
    using Shared = RenderScene::Packet;

    // D3D9 samples at integer window coordinates. The helper uses i + 0.5
    // and subtracts the raster offset before unprojection. Include the
    // origin change in both frames so it cancels in motion vectors.
    inline void SetRasterOffsets(FrameData& frame, const float (&current)[2], const float (&previous)[2])
    {
        for (int axis = 0; axis < 2; ++axis)
        {
            frame.Jitter[axis] = GtaIV::D3D9Raster::Offset(current[axis]);
            frame.PreviousJitter[axis] = GtaIV::D3D9Raster::Offset(previous[axis]);
        }
    }

    // Both zeroes are intentional. Aerial perspective can account for
    // all extinction and the player can disable extra beam scattering.
    inline void SetVolumeFog(FrameData& frame, float density, float aerialExtinction, float lightBoost)
    {
        frame.FogDensity = density > aerialExtinction ? density - aerialExtinction : 0.f;
        frame.FogLightDensity = density * lightBoost;
    }

    // Translate the game's shader families at the producer boundary.
    namespace InstanceFlags
    {
        using namespace RenderScene::InstanceFlags;
        constexpr uint32_t Building = RenderScene::MaterialTraits::StaticArchitecture;
        constexpr uint32_t Object = RenderScene::MaterialTraits::StaticProp;
        constexpr uint32_t Vehicle = RenderScene::MaterialTraits::DynamicRigid;
        constexpr uint32_t Ped = RenderScene::MaterialTraits::DynamicSkinned;
        constexpr uint32_t Storefront = RenderScene::MaterialTraits::ThinTransmissive;
        constexpr uint32_t EmissiveNight = RenderScene::MaterialTraits::TimeModulatedEmissive;
        constexpr uint32_t Ticker = RenderScene::MaterialTraits::AnimatedEmissive;
        constexpr uint32_t Foliage = RenderScene::MaterialTraits::ThinSubsurface;
        constexpr uint32_t CarPaint = RenderScene::MaterialTraits::Clearcoat;
        constexpr uint32_t VehiclePart = RenderScene::MaterialTraits::ArticulatedPart;
        constexpr uint32_t VehicleLamp = RenderScene::MaterialTraits::ControlledEmitter;
        constexpr uint32_t Hair = RenderScene::MaterialTraits::Strands;
        constexpr uint32_t Fence = RenderScene::MaterialTraits::CutoutGrid;
        constexpr uint32_t Grass = RenderScene::MaterialTraits::GroundCover;
        constexpr uint32_t Road = RenderScene::MaterialTraits::Pavement;
    }
    namespace LightFlags
    {
        using namespace RenderScene::LightFlags;
        constexpr uint32_t Vehicle = RenderScene::LightFlags::MovingSource;
    }

    // A facade can share one broad highlight between stone and glass.
    // G-buffer R holds half the weighted specular mask. Use the same
    // 0.50..0.85 mask interval as the secondary hit material.
    inline constexpr std::array<float,4> WindowFinish{0.35f, 0.25f, 1.f / 0.175f, 0.88f};
    // Fade the native sky correction out before the 113/255 facade panes.
    inline constexpr float WallFadeWidth = 0.08f;
    inline constexpr float WallGlossEnd = WindowFinish[0] + WallFadeWidth;

    // These are properties of the source shaders, kept with the adapter
    // so old recordings can be translated without the game or its runtime.
    // Five rows of orange corona sprites, including signs in building atlases.
    constexpr uint32_t TickerStyle = RenderScene::DisplayStyle(5,8.38f,4.21f,0.f,true);
    static_assert(TickerStyle != 0);

    inline void SetMaterialInputs(FrameData& frame, uint32_t signalRows)
    {
        auto& m = frame.Materials;
        // Deferred world normals store three refinement fields in alpha.
        m.FractionScale[0] = 0.998046875f;
        m.FractionScale[1] = 7.984375f;
        m.FractionScale[2] = 63.875f;
        m.Carry = 0.125f;
        m.ChannelScale = 256.f;
        m.Bias = -127.999992f;
        // gta_ped_skin and gta_ped_skin_blendshape use AG when A+R <= 1.
        m.Normals[0] = {{1.f,0.f,0.f,1.f},1.f,3u,0u,1u};
        // The coverage target contains the host's additional grass draws.
        m.CoverageFamily = InstanceFlags::Foliage;
        m.CoverageRoughness = 0.62f;
        m.CoverageSpecular = 0.025f;
        m.CutoutDefault = 0.45f;
        m.StrandMinified = 0.24f;
        m.CutoutJitter = 0.28f;
        m.CutoutReference[0] = 0.51f;
        m.CutoutReference[1] = 0.32f;
        m.CutoutReference[2] = 0.43f;
        m.CutoutReference[3] = 0.60f;
        // BM_traff_colors has three rows. PS 11B uses a solid disc on
        // reflective housings. Other fixtures sample the original atlas.
        constexpr float tint[3][3] = {{1.f,0.f,0.f},{1.f,0.5f,0.05f/12.f},{0.015f,1.f,0.015f}};
        frame.EmissionBandCount = 4;
        for (uint32_t group=0; group<4; ++group)
        {
            const uint32_t row = (signalRows >> (2u*group)) & 3u;
            auto& band = m.Bands[group];
            band = {};
            band.Revision = row;
            if (row >= 3) continue;
            band.Axis[1] = 1.f;
            band.Lower = row == 0 ? -65536.f : float(row)/3.f;
            band.Upper = row == 2 ? 65536.f : float(row+1)/3.f;
            for (unsigned c=0; c<3; ++c) band.SolidColour[c] = tint[row][c];
        }
    }

    // Only the lens mesh is visible in reflections. The red projection
    // provides road illumination and has no asymmetric headlight cutoff.
    constexpr bool IsBrakeProjection(const Light& light)
    {
        namespace F = LightFlags;
        return (light.Flags & (F::Vehicle | F::Spot | F::Emergency | F::Fill)) == (F::Vehicle | F::Spot) &&
            light.Color[0] > 3.f * light.Color[1] && light.Color[0] > 3.f * light.Color[2];
    }

    // GTA supplies light volumes, not visible spheres. Preserve direct
    // lighting and shadows. Meshes and captured sprites provide emission.
    constexpr void FinalizeLight(Light& light)
    {
        light.Flags &= ~LightFlags::Lamp;
    }

    inline void SetLightProperties(Light& light)
    {
        if (!(light.Flags & LightFlags::Vehicle)) return;
        if (light.Flags & LightFlags::Fill)
            light.Flags |= LightFlags::WrappedFill | LightFlags::OccludeFill;
        else if ((light.Flags & LightFlags::Spot) && !IsBrakeProjection(light))
            light.Flags |= LightFlags::AsymmetricBeam;
    }

    inline void SetTintProperties(Instance& instance)
    {
        constexpr auto paint = InstanceFlags::Vehicle | InstanceFlags::CarPaint;
        if ((instance.Flags & paint) == paint && !(instance.Surface & SurfaceFlags::LodTransition))
            instance.Surface |= SurfaceFlags::TintNeutral;
    }

    inline void MappingName(wchar_t (&name)[96], uint32_t process)
    {
        std::swprintf(name, 96, L"Local\\GTAIV.EFLC.FusionFix.DXR.%u.%u", process, Version);
    }
}
