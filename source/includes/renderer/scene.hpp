#pragma once

#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace RenderScene
{
    constexpr uint32_t Magic = 0x46525441; // FRTA
    constexpr uint32_t Version = 51;
    constexpr uint32_t ReflectionViewCount = 9; // normal output and eight diagnostics

    // Retain indexed streams for optional CPU refinement and GPU page feedback.
    // Producers change the scene epoch on a toggle so a warm BLAS is never
    // missing the original indices. No additional packet payload is required.
    constexpr uint32_t DetailEpoch = 0x20000000u;
    constexpr uint32_t RasterEpoch = 0x80000000u;
    constexpr size_t MaxInstances = 32768;
    constexpr size_t GeometryCapacity = 6u << 20;
    // A 2048-square BC3 chain needs 5.34 MiB before the record header.
    constexpr size_t TextureCapacity = 8u << 20;
    constexpr uint32_t MaxNewMeshes = 192;
    constexpr uint32_t BlasAlignment = 64u << 10;
    constexpr uint32_t MinBlasBudgetMiB = 64;
    constexpr uint32_t DefaultBlasBudgetMiB = 1024;
    constexpr uint32_t MaxBlasBudgetMiB = 2048;
    constexpr uint32_t StorefrontBlasBudgetBytes = 16u << 20;
    constexpr uint32_t MaxLights = 256;
    constexpr float StorefrontRange = 80.0f;

    enum class TextureTier : uint32_t { Fallback, Standard, Detailed, Close, Count };
    constexpr uint32_t TextureTierCount = uint32_t(TextureTier::Count);
    constexpr uint32_t TextureSide(TextureTier tier) { return 64u << uint32_t(tier); }
    constexpr uint32_t TextureSlots(uint32_t blasBudgetMiB, TextureTier tier)
    {
        // MaxTextureSlots == 8192: 1024 Close (up to 2K + normal/spec), 2048 Detailed (up to 1K),
        // 2560 Standard, 2560 Fallback. Scales down smoothly on lower-VRAM cards.
        constexpr uint32_t counts[TextureTierCount] = { 2560, 2560, 2048, 1024 };
        const uint32_t scale = blasBudgetMiB < 512u ? blasBudgetMiB : 512u;
        return counts[uint32_t(tier)] * scale / 512u;
    }
    // Slot IDs keep fixed ranges, while the actual GPU allocation scales with the budget.
    constexpr uint32_t TextureBase(TextureTier tier)
    {
        uint32_t base = 0;
        for (uint32_t i = 0; i < uint32_t(tier); ++i)
            base += TextureSlots(DefaultBlasBudgetMiB, TextureTier(i));
        return base;
    }
    constexpr uint32_t MaxTextureSlots = TextureBase(TextureTier::Count);

    namespace GeometryFlags
    {
        constexpr uint32_t HasUvs = 1u << 0; // followed by Vertices * uint32_t packed half2 UVs after Indices
        constexpr uint32_t UnitUV = 1u << 10; // HasUvs stores UNORM16x2 instead of half2
        constexpr uint32_t Cutout = 1u << 1; // alpha-tested foliage/fence (non-opaque BLAS geometry)
        constexpr uint32_t Dynamic = 1u << 2; // BLAS built with ALLOW_UPDATE and persistent VB/IB
        constexpr uint32_t Deform = 1u << 8; // eight matrices for bounds and a 3x3x3 displacement field
        constexpr uint32_t VertexUpdate = 1u << 3; // palette only, refit existing Dynamic BLAS
        constexpr uint32_t Storefront = 1u << 4; // uses the storefront BLAS budget
        constexpr uint32_t HasColors = 1u << 5; // followed by Vertices * uint32_t packed RGBA8 or auxiliary UV after UVs
        constexpr uint32_t AmbientVisibility = 1u << 11; // HasColors RG supplies two ambient visibility channels
        constexpr uint32_t HasNormals = 1u << 9; // bind or object-space oct32 after UVs and colors
        constexpr uint32_t Tangents = 1u << 7;
        constexpr uint32_t Emissive = 1u << 6; // non-opaque candidates must not be reported twice
    }

    static_assert(!(GeometryFlags::Deform & (GeometryFlags::HasUvs | GeometryFlags::Cutout |
        GeometryFlags::Dynamic | GeometryFlags::VertexUpdate | GeometryFlags::Storefront |
        GeometryFlags::HasColors | GeometryFlags::HasNormals | GeometryFlags::UnitUV | GeometryFlags::Tangents | GeometryFlags::Emissive)));

    // Only the two visibility channels survive the upload. One DWORD
    // per triangle keeps normals and tangents at their original precision.
    constexpr uint32_t PackAmbientCorner(uint32_t rgba)
    {
        const auto channel = [](uint32_t x) { return ((x & 255u)*31u+127u)/255u; };
        return channel(rgba) | (channel(rgba >> 8u) << 5u);
    }

    constexpr uint32_t UnpackAmbientCorner(uint32_t corner)
    {
        const auto channel = [](uint32_t x) { return ((x & 31u)*255u+15u)/31u; };
        return channel(corner) | (channel(corner >> 5u) << 8u);
    }

    constexpr uint32_t ColourWordsPerTriangle(uint32_t flags)
    {
        return !(flags & GeometryFlags::HasColors) ? 0u : (flags & GeometryFlags::AmbientVisibility) ? 1u : 3u;
    }

    // Model-space float3 positions, uint32 indices, optional packed UVs,
    // auxiliary colors and oct32 normals. Each attribute stream is per vertex.
    struct Geometry
    {
        uint64_t Id;
        uint32_t Vertices;
        uint32_t Indices;
        uint32_t Flags;
        uint32_t Reserved;
    };

    // Dynamic meshes append 8 bytes of weights and bone indices per vertex on first
    // use, then Reserved float4x3 matrices. Refits only publish those matrices.
    inline uint64_t GeometryPayload(const Geometry& g)
    {
        const uint64_t bones = uint64_t(g.Reserved) * 48;
        if (g.Flags & GeometryFlags::VertexUpdate) return bones;
        const uint64_t stride = 12 + ((g.Flags & GeometryFlags::HasUvs) ? 4 : 0) +
            ((g.Flags & GeometryFlags::HasColors) ? 4 : 0) + ((g.Flags & GeometryFlags::HasNormals) ? 4 : 0) +
            ((g.Flags & GeometryFlags::Dynamic) ? 8 : 0);
        return stride * g.Vertices + uint64_t(g.Indices) * 4 + bones;
    }

    namespace TextureFlags
    {
        constexpr uint32_t Srgb = 1u << 0;
        constexpr uint32_t FormatMask = 7u << 1; // 0: RGBA8, 1: BC1, 2: BC2, 3: BC3
        constexpr uint32_t Bc1 = 1u << 1;
        constexpr uint32_t Bc2 = 2u << 1;
        constexpr uint32_t Bc3 = 3u << 1;
        constexpr uint32_t MipShift = 4u;
        constexpr uint32_t MipMask = 15u << 4u;
    }
    constexpr uint32_t MaxBindlessTextures = 8192; // 1024 Close + 2048 Detailed + 2560 Standard + 2560 Fallback

    struct TextureRecord
    {
        uint32_t Slot;  // 1-based, assigned by the game and reused when no instance in this snapshot references its old contents
        uint32_t Width;
        uint32_t Height;
        uint32_t Flags; // bit 0: sRGB, bits 1..3: BC format, bits 4..7: mip count
        // Followed by TexturePayloadBytes(*this) bytes
    };

    constexpr uint32_t MaxTextureMips = 12; // 2048 down to 1
    constexpr uint32_t TextureUploadLevels(const TextureRecord& t)
    {
        if (!(t.Flags & TextureFlags::FormatMask)) return 1;
        const uint32_t requested = (t.Flags & TextureFlags::MipMask) >> TextureFlags::MipShift;
        const uint32_t levels = std::bit_width(t.Width | t.Height);
        return requested == 0 ? 1 : requested < levels ? requested : levels;
    }

    inline uint64_t TexturePayloadBytes(const TextureRecord& t)
    {
        const uint32_t fmt = t.Flags & TextureFlags::FormatMask;
        if (!fmt) return uint64_t(t.Width) * t.Height * 4u;
        const uint64_t blockBytes = fmt == TextureFlags::Bc1 ? 8u : 16u;
        const uint32_t mips = TextureUploadLevels(t);
        uint64_t total = 0;
        uint32_t w = t.Width, h = t.Height;
        for (uint32_t m = 0; m < mips; ++m)
        {
            total += uint64_t((w + 3u) / 4u) * uint64_t((h + 3u) / 4u) * blockBytes;
            w = w > 1u ? (w >> 1u) : 1u;
            h = h > 1u ? (h >> 1u) : 1u;
        }
        return total;
    }

    namespace InstanceFlags
    {
        constexpr uint32_t StaticArchitecture = 1u << 0;
        constexpr uint32_t StaticProp = 1u << 1;
        constexpr uint32_t DynamicRigid = 1u << 2;
        constexpr uint32_t DynamicSkinned = 1u << 3;
        constexpr uint32_t ThinTransmissive = 1u << 4;
        constexpr uint32_t Emissive = 1u << 5;
        constexpr uint32_t EmissiveOnly = 1u << 6;
        constexpr uint32_t TimeModulatedEmissive = 1u << 7;
        // Higher flags except the CPU-only ArticulatedPart travel in extraFlags at byte 92.
        constexpr uint32_t AnimatedEmissive = 1u << 8;
        constexpr uint32_t ThinSubsurface = 1u << 10;
        constexpr uint32_t Clearcoat = 1u << 11;
        constexpr uint32_t ArticulatedPart = 1u << 12;
        constexpr uint32_t ControlledEmitter = 1u << 13;
        constexpr uint32_t Strands = 1u << 14;
        constexpr uint32_t CutoutGrid = 1u << 15;
        constexpr uint32_t GroundCover = 1u << 16;
        constexpr uint32_t ThinGlass = 1u << 17;
        constexpr uint32_t Metal = 1u << 18;
        constexpr uint32_t Masonry = 1u << 19;
        constexpr uint32_t Fabric = 1u << 20;
        constexpr uint32_t Plastic = 1u << 21;
        constexpr uint32_t Layer = 1u << 22;
        constexpr uint32_t Pavement = 1u << 23;
        // Controlled emitters use a one-based control row in the upper byte.

        constexpr uint32_t WindowPane = 1u << 9; // already sampled by the dedicated glass area lights
    }

    namespace MaterialTraits = InstanceFlags;

    // Updated with FrameSerial, independently of mesh and transform uploads.
    constexpr uint32_t MaxEmissiveDraws = 512;
    struct EmissiveDraw
    {
        float U[3], Strength;
        float V[3], Active; // 0 = original material, 1 = captured, 2 = recently changed
    };
    static_assert(sizeof(EmissiveDraw) == 32);

    // Low bits of MaterialSlots on emissive geometry only. Keep the high word for UV animation.
    constexpr uint32_t EmissionBandMask = 0x1fffu; // one-based on emissive-only geometry
    constexpr uint32_t SolidEmission = 1u << 13; // use the band colour without a texture
    constexpr uint32_t MaxEmissionBands = 16;
    struct EmissionBand
    {
        float Axis[2], Lower, Upper; // lower <= dot(triangle UV centroid, axis) < upper
        float SolidColour[3];        // linear RGB for SolidEmission
        uint32_t Revision;           // low four bits invalidate reflected history
    };
    static_assert(sizeof(EmissionBand) == 32);
    constexpr uint32_t Additive = 1u << 15; // SRCALPHA / ONE
    constexpr uint32_t UnscaledAdditive = Additive | (1u << 14); // ONE / ONE

    namespace SurfaceFlags
    {
        constexpr uint32_t Dry = 1u;
        constexpr uint32_t Opaque = 2u;
        constexpr uint32_t SecondUV = 4u;
        constexpr uint32_t Livery = 8u;
        constexpr uint32_t Skin = 16u;
        constexpr uint32_t Interior = 32u;
        constexpr uint32_t Tint = 64u;
        constexpr uint32_t DamageWeights = 128u;
        constexpr uint32_t RemoveBake = 256u;
        constexpr uint32_t LodParent = 512u;
        constexpr uint32_t FamilyShift = 11; // 3 bits for map placement overrides
        constexpr uint32_t Pbr = 1u << 14;
        // MaterialSlots carries linear tangent normal (low) and roughness G / metallic B (high).
        // Optional HasColors stream carries packed octahedral object-space normals.
        constexpr uint32_t PbrMaps = 1u << 15;
        // Available outside LOD transitions. The specular texture carries
        // linear gloss in A and reflectance in a selected RGB channel.
        constexpr uint32_t FlakeFinish = 1u << 16;
        constexpr uint32_t ReflectanceShift = 17; // 0/1 R, 2 G, 3 B
        constexpr uint32_t GlossInAlpha = 1u << 19; // use ReflectanceShift for the intensity channel
        constexpr uint32_t NormalLayoutShift = 20; // bits 20..22, zero = RG
        constexpr uint32_t TintNeutral = 1u << 23; // tint bright neutral texels with AlbedoRgb8
        constexpr uint32_t WeightedSpecular = 1u << 24; // Tint RGB weights and A gloss power, exclusive with Tint
        constexpr uint32_t NormalScaleShift = 25; // 0 = default, 1..127 = (code-1)/32
        constexpr uint32_t LodTransition = 1024u; // bits 16..23: detail coverage, 24..31: group seed
    }

    namespace WaterContact
    {
        constexpr uint32_t KindMask = 255u;
        constexpr uint32_t Wade = 1u, Swim = 2u, Hull = 3u, Downwash = 4u, Submerged = 5u, Solid = 6u, Airborne = 7u;
        // Projected half width and distances along the local forward axis.
        // Zero extra bytes retain the point-source wake used by older archives.
        constexpr uint32_t HullShape(uint32_t halfWidthCm, uint32_t aftDm, uint32_t forwardDm)
        {
            return Hull | ((halfWidthCm & 255u) << 8) | ((aftDm & 255u) << 16) | ((forwardDm & 255u) << 24);
        }
    }

    // Shared RGB exponent for channel masks whose weights exceed one.
    // Code zero retains the original UNORM8 encoding.
    struct ChannelWeights
    {
        uint32_t rgb, exponent;

        static constexpr ChannelWeights Pack(float r, float g, float b)
        {
            uint32_t e = 0;
            while (e < 3 && (r > float(1u<<e) || g > float(1u<<e) || b > float(1u<<e))) ++e;
            const auto code = [scale=float(1u<<e)](float v) {
                return !(v > 0.f) ? 0u : v >= scale ? 255u : uint32_t(v*(255.f/scale)+0.5f);
            };
            return {code(r) | (code(g)<<8) | (code(b)<<16),e};
        }
    };

    using SpecularWeights = ChannelWeights;

    // Vertex-coloured layers use the texture as a coverage mask. Store the
    // shared exponent in the unused high byte of the layer's Tint word.
    constexpr uint32_t PackLayerMask(float r, float g, float b)
    {
        const auto weights = ChannelWeights::Pack(r,g,b);
        return weights.rgb | (weights.exponent << 24);
    }

    // Runtime scene keys frequently mix float bit patterns. Rotate between
    // words so two changed sign bits cannot cancel through odd multiplication.
    constexpr uint32_t MixSceneWord(uint32_t key, uint32_t word)
    {
        return std::rotl(key ^ word,13) * 16777619u;
    }

    struct Instance
    {
        uint64_t Id;
        float Transform[3][4];
        uint32_t Flags;
        uint32_t AlbedoRgb8; // low 24 bits BBGGRR tint, 0 = default neutral. Upper bits hold per-instance options.
        uint32_t MaterialSlots; // normal/specular slots, or emission band and flags (low) and draw index (high)
        uint32_t Owner; // instance identity for rigid motion
        uint32_t DiffuseTextureSlot; // 0 = none
        uint32_t Reserved; // emissive multiplier as float bits, packed PBR, coating, masked finish or optical properties
        uint32_t Contact; // WaterContact kind and optional footprint, one source per Owner
        float WaterZ;
        uint32_t Surface, Layers; // dirt (low), livery (high) texture slots
        uint32_t Tint; // RGB tint or weighted specular RGB, power = (A/255)^2 * 2048
        uint32_t Damage; // damage texture slot and one-based palette row

        // Reserved contact code for a residency request without a visible
        // placement. It pins the mesh for eviction and pose scheduling only.
        constexpr void SetResidencyOnly() { Contact = 255u; }
        constexpr bool ResidencyOnly() const { return Contact == 255u; }

        // Primary visibility is per placement. The same geometry remains
        // available to shadows, reflections and indirect lighting.
        constexpr void SetCameraVisible(bool visible)
        {
            constexpr uint32_t hidden = 1u << 24;
            AlbedoRgb8 = visible ? (AlbedoRgb8 & ~hidden) : (AlbedoRgb8 | hidden);
        }
        constexpr bool CameraVisible() const { return !(AlbedoRgb8 & (1u << 24)); }

        // An opaque cover can have a recessed controlled emitter behind it.
        // Both placements must have the same nonzero rigid owner.
        constexpr void SetEmitterCover(bool enabled)
        {
            constexpr uint32_t cover = 1u << 25;
            AlbedoRgb8 = enabled ? (AlbedoRgb8 | cover) : (AlbedoRgb8 & ~cover);
        }
        constexpr bool EmitterCover() const { return (AlbedoRgb8 & (1u << 25)) != 0; }

        // A moving planar inset lies in local XY within [-1,1], facing +Z.
        // Its backing supplies camera depth and ordinary scene occlusion.
        constexpr void SetPlanarReflector(bool enabled)
        {
            constexpr uint32_t bit = 1u << 26;
            AlbedoRgb8 = enabled ? (AlbedoRgb8 | bit) : (AlbedoRgb8 & ~bit);
        }
        constexpr bool PlanarReflector() const { return (AlbedoRgb8 & (1u << 26)) != 0; }

        // On Layer, HasColors supplies RGBA and Tint holds PackLayerMask.
        // Otherwise HasColors modulates base colour. With SecondUV, retain the two
        // overlay coordinates as signed fixed point and tint as RGB444.
        constexpr void SetVertexTint(bool enabled)
        {
            constexpr uint32_t bit = 1u << 27;
            AlbedoRgb8 = enabled ? (AlbedoRgb8 | bit) : (AlbedoRgb8 & ~bit);
        }
        constexpr bool VertexTint() const { return (AlbedoRgb8 & (1u << 27)) != 0; }

        // Accept opaque RGB from the optional camera albedo layer. Its
        // alpha channel remains reserved for projected decal coverage.
        constexpr void SetCameraAlbedo(bool enabled)
        {
            constexpr uint32_t bit = 1u << 28;
            AlbedoRgb8 = enabled ? (AlbedoRgb8 | bit) : (AlbedoRgb8 & ~bit);
        }
        constexpr bool CameraAlbedo() const { return (AlbedoRgb8 & (1u << 28)) != 0; }

        constexpr void SetSpecularWeightExponent(uint32_t exponent)
        {
            AlbedoRgb8 = (AlbedoRgb8 & 0x3fffffffu) | ((exponent & 3u)<<30);
        }
        constexpr uint32_t SpecularWeightExponent() const
        {
            return (Surface & (SurfaceFlags::WeightedSpecular | SurfaceFlags::LodTransition)) &&
                !(Surface & (SurfaceFlags::Tint | SurfaceFlags::PbrMaps)) ? AlbedoRgb8 >> 30 : 0u;
        }

        // Optional polished regions of an opaque, mixed material. Tint
        // selects the reflectance channel(s) and carries the gloss power.
        // Reserved holds the mask interval, peak F0 and roughness scale.
        constexpr bool CanMaskFinish() const
        {
            constexpr auto incompatible = InstanceFlags::Emissive | InstanceFlags::EmissiveOnly |
                InstanceFlags::ThinGlass | InstanceFlags::ThinTransmissive | InstanceFlags::Clearcoat |
                InstanceFlags::Layer | InstanceFlags::WindowPane;
            return (MaterialSlots >> 16) && (Tint & 0x00ffffffu) && (Tint >> 24) &&
                (Surface & (SurfaceFlags::WeightedSpecular | SurfaceFlags::LodTransition)) &&
                !(Flags & incompatible) && !PlanarReflector() &&
                !(Surface & (SurfaceFlags::Tint | SurfaceFlags::Pbr | SurfaceFlags::PbrMaps));
        }
        constexpr bool MaskedFinish() const
        {
            return (AlbedoRgb8 & (1u << 29)) && CanMaskFinish() &&
                (Reserved & 255u) < ((Reserved >> 8) & 255u) &&
                ((Reserved >> 16) & 255u) && (Reserved >> 24);
        }
        constexpr bool SetMaskedFinish(float low, float high, float peakF0, float roughnessScale)
        {
            if (!CanMaskFinish() || !(low >= 0.f && high <= 1.f && low < high &&
                peakF0 > 0.f && peakF0 <= 1.f && roughnessScale > 0.f && roughnessScale <= 1.f)) return false;
            const auto code = [](float x) { return uint32_t(x*255.f+0.5f); };
            if (code(low) >= code(high) || !code(peakF0) || !code(roughnessScale)) return false;
            Reserved = code(low) | (code(high)<<8) | (code(peakF0)<<16) | (code(roughnessScale)<<24);
            AlbedoRgb8 |= 1u << 29;
            return true;
        }
    };

    // Texture-driven finishes retain both material maps. Zero keeps the
    // implicit coating on legacy packets. Explicit PBR uses its own film code.
    constexpr bool CanSetCoating(const Instance& item)
    {
        return (item.Flags & InstanceFlags::Clearcoat) &&
            !(item.Flags & (InstanceFlags::Emissive | InstanceFlags::EmissiveOnly |
                InstanceFlags::Layer | InstanceFlags::ThinGlass)) && !(item.Surface & SurfaceFlags::Pbr);
    }

    constexpr uint32_t PackCoating(float strength, float maxRoughness, float saturation,
        float edgeRed, float edgeGreen, float edgeBlue)
    {
        if (!(strength >= 0.f && strength <= 2.f && maxRoughness >= 0.f && maxRoughness <= 1.f &&
            saturation >= 0.f && saturation <= 2.f && edgeRed >= 0.f && edgeRed <= 0.155f &&
            edgeGreen >= 0.f && edgeGreen <= 0.155f && edgeBlue >= 0.f && edgeBlue <= 0.155f)) return 0;
        // One-based strength leaves zero reserved even for a fully disabled finish.
        return (1u + uint32_t(strength*31.f+0.5f)) | (uint32_t(maxRoughness*31.f+0.5f)<<6) |
            (uint32_t(saturation*31.f+0.5f)<<11) | (uint32_t(edgeRed*200.f+0.5f)<<17) |
            (uint32_t(edgeGreen*200.f+0.5f)<<22) | (uint32_t(edgeBlue*200.f+0.5f)<<27);
    }

    constexpr bool SetCoating(Instance& item, uint32_t finish, float coverage = 1.f)
    {
        const auto code = finish & 63u;
        if (!CanSetCoating(item) || !code || !(coverage >= 0.f && coverage <= 1.f)) return false;
        item.Reserved = (finish & ~63u) | (1u + uint32_t((code-1u)*coverage+0.5f));
        return true;
    }

    // Optional Reserved word for a planar inset. Column 2 carries the
    // optical axis independently of the XY outline. Zero keeps a flat
    // reflection with only the usual ray origin bias.
    constexpr uint32_t PackReflectorOptics(float viewScale, float clearanceMetres)
    {
        if (!(viewScale >= 1.f && viewScale <= 4.f &&
            clearanceMetres >= 0.f && clearanceMetres <= 0.255f)) return 0;
        return 0xd1000000u | (uint32_t(clearanceMetres*1000.f+0.5f)<<16) |
            uint32_t(viewScale*1024.f+0.5f);
    }

    // Dedicated non-emissive sheets can use the override word without
    // displacing normal or specular texture slots. Dimensions are metric.
    // Pigmented sheets use texture alpha as diffuse surface coverage.
    // Optional vertex RGB and material tint modulate that surface only.
    constexpr bool SetPaneOptics(Instance& item, float thicknessMetres, float indexOfRefraction, bool pigmented = false)
    {
        if (!(item.Flags & InstanceFlags::ThinGlass) ||
            (item.Flags & (InstanceFlags::Emissive | InstanceFlags::EmissiveOnly | InstanceFlags::Layer)) ||
            (item.Surface & SurfaceFlags::Pbr) ||
            !(thicknessMetres >= 0.000001f && thicknessMetres <= 0.065535f &&
              indexOfRefraction >= 1.f && indexOfRefraction <= 4.f)) return false;
        item.Reserved = (pigmented ? 0xb0000000u : 0xa0000000u) | (uint32_t(indexOfRefraction*1000.f+0.5f)<<16) |
            uint32_t(thicknessMetres*1000000.f+0.5f);
        return true;
    }

    // Closed boundaries are opt-in. The low colour bytes specify linear
    // transmission through one metre, independent of the surface tint.
    constexpr bool ClosedMedium(const Instance& item)
    {
        return (item.Flags & InstanceFlags::ThinGlass) && (item.Reserved>>24) == 0xc1u &&
            !(item.Flags & (InstanceFlags::Emissive | InstanceFlags::EmissiveOnly |
                InstanceFlags::Layer | InstanceFlags::ThinTransmissive)) &&
            !item.PlanarReflector() && !(item.Surface & SurfaceFlags::Pbr) &&
            (item.Reserved & 4095u) >= 1000u && (item.Reserved & 4095u) <= 4000u;
    }

    constexpr bool SetClosedMedium(Instance& item, float ior, uint32_t priority, uint32_t transmission = 0xffffffu)
    {
        if (!(ior >= 1.f && ior <= 4.f) || priority > 255u || transmission > 0xffffffu) return false;
        Instance next = item;
        next.Reserved = 0xc1000000u | (priority<<16) | uint32_t(ior*1000.f+0.5f);
        if (!ClosedMedium(next)) return false;
        next.AlbedoRgb8 = (next.AlbedoRgb8 & 0xff000000u) | transmission;
        item = next;
        return true;
    }

    namespace LightFlags
    {
        constexpr uint32_t AsymmetricBeam = 1u << 12; // horizontal spot with a raised right-hand cutoff
        // Optional additive scattering inside the light's existing influence.
        // Bits 13..21 encode radius / light radius in units of 1/256.
        // Bits 22..31 encode peak scattering gain in units of 1/32.
        constexpr uint32_t VolumeMask = 0xffffe000u;
        constexpr uint32_t Volume(float radiusFraction, float gain)
        {
            if (!(radiusFraction > 0.f && gain > 0.f)) return 0u;
            const auto radius = radiusFraction >= 511.f/256.f ? 511u : uint32_t(radiusFraction*256.f+0.5f);
            const auto peak = gain >= 1023.f/32.f ? 1023u : uint32_t(gain*32.f+0.5f);
            return radius && peak ? (radius<<13u) | (peak<<22u) : 0u;
        }
        constexpr float VolumeGain(uint32_t flags) { return float(flags >> 22u) / 32.f; }

        constexpr uint32_t Spot = 1u << 0;
        constexpr uint32_t Fill = 1u << 1;
        constexpr uint32_t MovingSource = 1u << 2;
        constexpr uint32_t Lamp = 1u << 3; // visible aperture of a map lamp or vehicle light
        constexpr uint32_t Emergency = 1u << 4; // native emergency vehicle flash
        constexpr uint32_t OccludeFill = 1u << 10; // test visibility to a fill emitter
        constexpr uint32_t WrappedFill = 1u << 11; // broad diffuse lobe
        constexpr uint32_t FixedSource = 1u << 9; // small phased light, deterministic direct visibility
        constexpr uint32_t DxrContact = 1u << 8; // native contact disabled for this light
        constexpr uint32_t OutdoorFill = 1u << 7; // drawn exterior point fill without a pane
        constexpr uint32_t Cinematic = 1u << 6;
        constexpr uint32_t Window = 1u << 5; // fill with area shadow geometry
    }

    struct Light
    {
        float Position[3];
        float InverseRadius;
        float Color[3];      // linear RGB * intensity
        uint32_t Flags;      // LightFlags
        // Window point fills reuse Direction for the pane center, OuterCos/InnerCos
        // for its horizontal half-axis and Pad[0] for its vertical half-height.
        float Direction[3];  // unit direction for spot lights
        float OuterCos;      // cos(outerCone)
        float InnerCos;      // cos(innerCone)
        float HalfSpacing; // paired beam, zero for single lamps
        // Window Pad[1] is the one-based published pane for a drawn fill, zero for shadow-only.
        // Moving spots use Pad[0] for an exactly representable owner reference
        // and beam channel. Zero means no verified owner (including older senders).
        // A negative Pad[0] on a direct light opts into vertex visibility
        // with weight saturate(visibility^2 + abs(Pad[0])).
        // A positive Pad[0] on an unwrapped spot fill enables the cone and
        // gives the slope of its diffuse response at normal incidence.
        float Pad[2];
    };

    namespace ReflectionFlags
    {
        constexpr uint32_t Enabled = 1u << 0;
        constexpr uint32_t FastChecker = 1u << 1;
        constexpr uint32_t HistoryValid = 1u << 2;
        constexpr uint32_t ResetCache = 1u << 3;
        constexpr uint32_t HasSsrMask = 1u << 4;
        constexpr uint32_t Storefronts = 1u << 5;
        constexpr uint32_t HasGlassSceneColor = 1u << 6; // shared pre-fog scene colour is available
        constexpr uint32_t HasEmissive = 1u << 7;
        constexpr uint32_t AmbientOcclusion = 1u << 8;
        constexpr uint32_t SunShadows = 1u << 9;
        constexpr uint32_t LocalShadows = 1u << 10;
        constexpr uint32_t DiffuseGI = 1u << 11;
        constexpr uint32_t Emissive = 1u << 12;
        constexpr uint32_t Adaptive = 1u << 13;
        constexpr uint32_t RoughRays = 1u << 14;
        constexpr uint32_t HasDiffuse = 1u << 15;
        constexpr uint32_t EnhancedInputs = 1u << 16;
        constexpr uint32_t Tiles = 1u << 17;
        constexpr uint32_t GlassCull = 1u << 18;
        constexpr uint32_t AsyncBuild = 1u << 19;
        constexpr uint32_t Budget = 1u << 20;
        constexpr uint32_t Filter = 1u << 21;
        constexpr uint32_t Profile = 1u << 22;
        constexpr uint32_t NrdDiffuse = 1u << 23; // transport only, consumed before helper flags are assigned
        constexpr uint32_t Reflections = 1u << 24;
        constexpr uint32_t ScreenAO = 1u << 25;
        constexpr uint32_t ScreenGI = 1u << 26;
        constexpr uint32_t Probes = 1u << 28;
        constexpr uint32_t Fog = 1u << 29;
        constexpr uint32_t Reservoirs = 1u << 30;
        constexpr uint32_t SurfaceLighting = AmbientOcclusion | SunShadows | LocalShadows | DiffuseGI | Emissive | Probes;
        constexpr uint32_t Lighting = SurfaceLighting | Fog;
    }

    // The producer can discover a cut after the host has prepared its
    // temporal inputs. Only an epoch change needs the scene drain watchdog.
    struct ScenePublication
    {
        bool retirePrevious = false;
        bool resetHistory = false;

        static constexpr ScenePublication Changes(bool epochChanged, uint32_t requested, uint32_t published)
        {
            const bool cut = (requested & ~published & ReflectionFlags::HistoryValid) != 0;
            return {epochChanged,epochChanged || cut};
        }
    };

    // A previous packet may still await submission while the next host scene
    // begins. Bridge only one pending acknowledgement, for unchanged effects
    // that the last completed submission actually recorded.
    struct ScreenHandoff
    {
        uint32_t frame = 0, serial = 0, flags = 0;

        constexpr uint32_t Select(uint32_t current, uint32_t submitted, uint32_t confirmed,
            uint32_t requested, bool pending, uint32_t skipped = 0, uint32_t localSerial = 0) const
        {
            if (!submitted) return 0;
            // A screen submission can omit local lighting or dispatch it
            // only for reservoirs. Require its separate shadow confirmation.
            // Publish writes LocalShadowSerial first, so it can already be
            // one packet ahead of the sampled ScreenSerial.
            if (!localSerial || (localSerial != confirmed && localSerial != submitted))
                requested &= ~ReflectionFlags::LocalShadows;
            if (confirmed == submitted) return requested & ~skipped;
            if (!pending || !serial || confirmed != serial || serial + 1u != submitted ||
                frame + 1u != current || !(requested & ReflectionFlags::HistoryValid)) return 0;
            return requested & flags;
        }
    };

    namespace WaterFlags
    {
        constexpr uint32_t Reflection = 1u;
        constexpr uint32_t Shadow = 2u;
        constexpr uint32_t Refraction = 4u;
        constexpr uint32_t Caustics = 8u;
        constexpr uint32_t GuideOnly = 16u; // scene inspection with ordinary water effects off

        constexpr bool Reflects(uint32_t flags, float intensity)
        {
            return (flags & Reflection) && intensity > 0.f;
        }
    }

    // Optional raster inputs for the current dispatch. Pass zero for
    // water when the producer has no matching guide for this camera.
    struct ScreenGuides
    {
        bool material, diffuse, preFog;

        // Probes can also sample this map on the compute queue. Keep host
        // copies, barrier placement and shader availability in agreement.
        static constexpr uint32_t MaxEnvironmentAge = 2;

        // Glass, mirrors and probes can validate an open sky direction from
        // the capture's radial depths alone, even without receiver IDs.
        static constexpr bool UseEnvironment(uint32_t flags, float agePlusOne)
        {
            return (flags & ReflectionFlags::Reflections) &&
                agePlusOne > 0.f && agePlusOne <= float(MaxEnvironmentAge + 1u);
        }

        // Replacing a trace also needs receiver IDs to distinguish vehicle
        // paint, and a moving-object height grid for foreground checks.
        static constexpr bool CanReuseEnvironmentHits(uint32_t flags, bool hasMaterial, uint32_t debugView,
            const float* eye, const float* environment)
        {
            if (!hasMaterial || !(flags & ReflectionFlags::HistoryValid) ||
                (debugView && debugView != 6u && debugView != 8u) || !UseEnvironment(flags, environment[3])) return false;
            const float x = eye[0] - environment[0], y = eye[1] - environment[1], z = eye[2] - environment[2];
            return x*x + y*y + z*z <= 1.f;
        }

        // Configuration reserves for all enabled modes. Per-frame copies
        // can also omit water reflection inputs at zero intensity.
        static constexpr ScreenGuides Required(uint32_t flags, uint32_t water, float waterIntensity = 1.f)
        {
            namespace F = ReflectionFlags;
            const bool reflection = (flags & F::Reflections) || WaterFlags::Reflects(water,waterIntensity);
            const bool surface = (flags & F::SurfaceLighting) != 0;
            return { reflection || surface, surface, reflection || (flags & F::DiffuseGI) };
        }
    };

    // Five rows of native billboard dots, one byte per column. Each straight
    // run has its own world origin and column step, including around corners.
    constexpr uint32_t MaxTickerRuns = 96;
    constexpr uint32_t MaxTickerColumns = 4096;
    struct TickerRun
    {
        float Origin[3], RowPitch;
        float Step[3];
        uint32_t Range; // low word first column, high word count
    };
    struct TickerData
    {
        // Low three bits indicate controlled, banded and flashing sources in
        // the screen colour. The remaining bits describe the emissive display.
        uint32_t Count, Columns, Dots, LensReplayMask;
        TickerRun Runs[MaxTickerRuns];
        uint8_t Masks[MaxTickerColumns];
    };
    static_assert(sizeof(TickerData) == 16 + 96 * 32 + 4096);

    // One byte per column, one bit per row. Zero denotes an invalid style.
    constexpr uint32_t DisplayStyle(uint32_t rows, float red, float green, float blue, bool projectOnWalls = false)
    {
        constexpr float peak = 255.f/24.f;
        if (!rows || rows>8 || !(red>=0 && red<=peak && green>=0 && green<=peak && blue>=0 && blue<=peak)) return 0;
        auto channel = [](float v) { return uint32_t(v*24.f+0.5f); };
        return 128u | (projectOnWalls ? 8u : 0u) | ((rows-1u)<<4u) |
            (channel(red)<<8u) | (channel(green)<<16u) | (channel(blue)<<24u);
    }

    constexpr uint32_t MaxWindows = 16;
    struct WindowEmitter
    {
        float Center[3], HalfHeight;
        float Axis[2], Strength, VerticalSign;
        uint32_t TextureSlot, CornerUV, AcrossUV, VerticalUV;
    };
    static_assert(sizeof(WindowEmitter) == 48);

    // Scene parameters that vary independently of the BLAS. Mirrored by SceneEffects (b2).
    struct AreaEmitter
    {
        float Center[3], Shape; // 0 off, 1 rectangle, 2 disc, 3 cylinder
        float Axis[3], Width;
        float Color[3], Height;
        float Reach, Pad[3];
    };
    struct Sprite
    {
        float Position[3], Radius;
        float Color[3], Opacity; // negative for alpha-composited particles
    };
    constexpr uint32_t MaxBillboards = 2048;
    constexpr uint32_t MaxFarVertices = 65536;
    constexpr uint32_t MaxFarIndices = 131072;

    struct FarVertex
    {
        float X, Y, Z;
        uint32_t ColorRgb8;
        uint32_t PackedNormal; // signed 10:10:10 normal (X, Y, Z in [-511..511])
    };
    namespace BillboardFlags
    {
        constexpr uint32_t SoftDepth = 1u, Lit = 2u, Covered = 4u, Triangle = 8u, Multiply = 16u;
        constexpr uint32_t RequireTexture = 32u, SurfaceLighting = 64u, Premultiplied = 128u;
        // Alpha acceptance mask in bits 8..10 (less, equal, greater), reference byte in bits 24..31.
        // Zero mask disables comparison. Producers should discard never-passing draws.
        constexpr uint32_t TestShift = 8u, ReferenceShift = 24u;
        // MeshFace stores a local triangle. MeshInstance stores a rigid basis in
        // Corners[].Offset and the first face and count (1..64) in Colors[0..1].
        constexpr uint32_t MeshFace = 1u << 12, MeshInstance = 1u << 13;
        constexpr uint32_t Atmospheric = 1u << 11; // attenuate additive radiance over the camera path
    }
    struct EffectCorner
    {
        float Offset[3]; // relative to the bounding sphere centre in world units
        uint32_t UV;     // two binary16 components
    };
    struct Billboard
    {
        float Position[3], Radius;
        float Color[3], Opacity; // negative = alpha-blended, positive = additive
        float Size[2], UvMin[2];
        float UvMax[2];
        uint32_t TextureSlot, Flags;
        EffectCorner Corners[3];
        uint32_t Colors[3]; // RGBA8, least significant byte first
        float Rotation;     // radians for a camera-facing quad
    };
    static_assert(sizeof(Billboard) == 128 && offsetof(Billboard, Corners) == 64);
    namespace RasterDisable
    {
        constexpr uint32_t DetailHold = 1u << 23, DetailKeys = 1u << 24, PinDetail = 1u << 29;
    }

    namespace PerfDisable
    {
        constexpr uint32_t EmptySegments = 1u;
        constexpr uint32_t Subsets = 2u;
        // Value 4 is reserved for older captures that disabled the diffuse hit pass.
        constexpr uint32_t Blockers = 8u;
        constexpr uint32_t SparseUploads = 16u;
        constexpr uint32_t Sort = 32u;
        constexpr uint32_t ShadowTop = 64u;
        constexpr uint32_t GpuGather = 128u;
        constexpr uint32_t SecondShadow = 256u;
        constexpr uint32_t LightGrid = 512u;
        constexpr uint32_t AsyncFog = 1024u;
        constexpr uint32_t ReuseSubsets = 2048u;
        constexpr uint32_t SparseLights = 4096u;
        constexpr uint32_t FogLights = 8192u;
        constexpr uint32_t FogBlockers = 16384u;
        constexpr uint32_t FogFilter = 32768u;
        constexpr uint32_t ResolveTile = 65536u;
        constexpr uint32_t FilterTile = 131072u;
        constexpr uint32_t TemporalTile = 262144u;
        constexpr uint32_t InstanceIndex = 524288u;
        constexpr uint32_t StaticVisibility = 1048576u;
        constexpr uint32_t PoseCopies = 2097152u;
        constexpr uint32_t MeshMembership = 4194304u;
        constexpr uint32_t DescriptorBlocks = 8388608u;
        constexpr uint32_t NeeUploads = 16777216u;
        constexpr uint32_t SignWeights = 33554432u;
        constexpr uint32_t LightingStores = 67108864u;
        constexpr uint32_t LightingTaps = 134217728u;
        constexpr uint32_t StableVisibility = 268435456u;
        constexpr uint32_t EmitterGeometry = 536870912u;
        constexpr uint32_t TextureLookups = 1073741824u;
        constexpr uint32_t ReceiverMaterials = 1u << 31;
    }

    // High bit of the per-frame quality word selects a camera diagnostic.
    constexpr uint32_t GeometryDebug = 1u << 31;
    struct PaintLighting
    {
        float Ambient[3], SpecularScale;
        float Hemisphere[3], SunGGX;
        float Gain, Fresnel, StretchSquared, Peak;
        float DiffuseScale, DiffuseBias, Valid;
        uint32_t DisabledQuality; // previously padding, zero enables all extensions
    };
    static_assert(sizeof(PaintLighting) == 64);

    struct Effects
    {
        float Rain[4]; // road, paint, cloth, falling rain
        uint32_t Debug, Areas, Distant, Particles;
        float Dimmers[64][16]; // 15 channels and fallback draw gain
        AreaEmitter Area[8];
        Sprite Far[128];
        Sprite Particle[64];
        uint32_t Sectors[64][4];
        float WaterWind[3]; // direction XY, weather strength
        uint32_t DisabledOptimizations; // formerly the reserved W component
        float ParticleShape[64][4]; // half extents XY, flash pull Z, optional one-based billboard index W
        float Blasts[8][4]; // water contact XYZ and monotonically increasing event number
        uint8_t Damage[64][64]; // local palette, first 56 bytes used per draw
        PaintLighting Paint;

        // Reuse three reserved scalars without changing the packet layout.
        // Visibility = 1 + dot(RG, weights.xy) - weights.z. Zero is neutral.
        constexpr float (&AmbientWeights())[3] { return Area[0].Pad; }
        constexpr const float (&AmbientWeights() const)[3] { return Area[0].Pad; }
    };
    static_assert(sizeof(Effects) == 17136);

    struct FogCloudTile
    {
        float Slope[2], InvStep[2];
        uint8_t Shade[64];
    };
    static_assert(sizeof(FogCloudTile) == 80);

    // Optional data-driven texture layouts. Channel indices use RGBA = 0..3.
    // Equal X indices give a fixed swizzle, e.g. AG for BC3 normal maps.
    constexpr uint32_t MaxNormalLayouts = 4;
    struct NormalLayout
    {
        float Mask[4], Threshold;
        uint32_t XBelow, XAbove, Y; // below includes equality
    };
    struct MaterialInputs
    {
        EmissionBand Bands[MaxEmissionBands];
        NormalLayout Normals[MaxNormalLayouts];
        // Optional low bits in screen normal alpha. Zero means RGB UNORM.
        float FractionScale[3], Carry;
        float ChannelScale, Bias;
        float CoverageRoughness, CoverageSpecular;
        uint32_t CoverageFamily; // flags for the optional screen cutout layer
        float CutoutDefault, StrandMinified, CutoutJitter;
        float CutoutReference[4]; // foliage, strands, perforated surfaces, grass
    };
    static_assert(sizeof(NormalLayout) == 32 && sizeof(MaterialInputs) == 704);
    static_assert(offsetof(MaterialInputs, Normals) == 512 && offsetof(MaterialInputs, FractionScale) == 640);
    static_assert(offsetof(MaterialInputs, CoverageFamily) == 672 && offsetof(MaterialInputs, CutoutReference) == 688);

    namespace CameraSampling
    {
        constexpr uint32_t Direct=1u, Secondary=2u, Tree=4u, MovingShadows=8u, MirrorLayer=16u;
        constexpr uint32_t DiffuseContinuation=64u;
        constexpr uint32_t Interactive=Direct|Secondary|Tree|MovingShadows|MirrorLayer|DiffuseContinuation;
        // Independent comparison switches. Recorded masks keep their estimator bits.
        constexpr uint32_t InlineSecond=128u, InlineFilm=256u, InlineSun=512u, AllCascades=1024u;
        constexpr uint32_t LegacySunKeys=2048u, NoFilmLighting=4096u, InlineFirst=8192u;
        constexpr uint32_t SmallFilmHistory=16384u;
        constexpr uint32_t NoGiReuse=32768u, NoWorldDiffuse=65536u, NoScreenLookup=131072u,
            NoWorldInterpolation=262144u, ExactReflections=524288u;
        constexpr uint32_t Diagnostics=NoGiReuse|NoWorldDiffuse|NoScreenLookup|NoWorldInterpolation|ExactReflections;
        constexpr uint32_t ConfidenceCache=1048576u;
        constexpr uint32_t AdaptiveGi=2097152u;
        constexpr uint32_t RegularizePaths=4194304u;
        constexpr uint32_t LampVisibility=8388608u;
        constexpr uint32_t GuideLamps=16777216u;
        constexpr uint32_t AdaptiveDi=33554432u;
        constexpr uint32_t VariableGiRate=67108864u;
        constexpr uint32_t PairedIrradiance=134217728u;
        constexpr uint32_t CoarseIrradiance=268435456u;
        constexpr uint32_t SobolCamera=536870912u;
        constexpr uint32_t BlueCamera=1073741824u;
        constexpr uint32_t RoughParent=2147483648u;
        constexpr uint32_t Experiments=ConfidenceCache|AdaptiveGi|RegularizePaths|LampVisibility|GuideLamps|
            AdaptiveDi|VariableGiRate|PairedIrradiance|CoarseIrradiance|SobolCamera|BlueCamera|RoughParent;
        constexpr uint32_t Allowed=Diagnostics|Experiments|Interactive|InlineSecond|InlineFilm|InlineSun|AllCascades|
            LegacySunKeys|NoFilmLighting|InlineFirst|SmallFilmHistory;
        constexpr uint32_t Reference=32u; // frozen scene, raw camera output for offline averaging
    }

    // Standalone camera experiments. Keep the recorded frame layout unchanged.
    namespace CameraStudy
    {
        constexpr uint32_t PowerMis=1u, PairLights=2u, MaterialRis=4u, FreshDi=8u;
        constexpr uint32_t Redistribute=16u, SkipDirection=32u, SkipMaterial=64u, SkipLobe=128u;
        constexpr uint32_t PathGuide=256u, DiffuseTail=512u;
        constexpr uint32_t Responsive=1024u, Fallback=2048u, SurfaceMotion=4096u, NoDemod=8192u;
        constexpr uint32_t Neural=16384u, TrainOnly=32768u;
        constexpr uint32_t Unified=65536u, General=131072u, NoShadowMaps=262144u, GlossyPrefix=524288u;
        constexpr uint32_t Storage=PathGuide|DiffuseTail;
        constexpr uint32_t Allowed=PowerMis|PairLights|MaterialRis|FreshDi|Redistribute|SkipDirection|SkipMaterial|SkipLobe|Storage|
            Responsive|Fallback|SurfaceMotion|NoDemod|Neural|TrainOnly|Unified|General|NoShadowMaps|GlossyPrefix;
    }

    struct CameraPathPolicy
    {
        uint32_t depth = 0, second = 0, third = 0, study = 0;
        constexpr bool operator==(const CameraPathPolicy&) const = default;
        constexpr bool Valid(uint32_t sampling) const
        {
            using namespace CameraSampling;
            if ((study & ~CameraStudy::Allowed) ||
                ((study & (CameraStudy::Storage|CameraStudy::Neural)) && !(sampling & ConfidenceCache)) ||
                ((study & CameraStudy::TrainOnly) && !(study & CameraStudy::Neural)) ||
                ((study & CameraStudy::Neural) && ((study & CameraStudy::Storage) ||
                    (sampling & (NoWorldDiffuse|PairedIrradiance|CoarseIrradiance)))) ||
                ((study & CameraStudy::GlossyPrefix) && !(study & CameraStudy::DiffuseTail)) ||
                ((study & CameraStudy::DiffuseTail) && (depth!=2u || (study & CameraStudy::PathGuide))) ||
                ((study & CameraStudy::Redistribute) && !(sampling & VariableGiRate)) ||
                ((study & CameraStudy::PairLights) && !(sampling & Tree)) ||
                ((study & (CameraStudy::PairLights|CameraStudy::MaterialRis)) && !(sampling & (Direct|Secondary))))
                return false;
            return depth <= 3u &&
                (!second || (depth != 1u && (sampling & CameraSampling::DiffuseContinuation) &&
                    second >= 25u && second <= 100u)) &&
                (!third || ((!depth || depth == 3u) && ((third >= 10u && third <= 90u) || third == 100u)));
        }
        constexpr uint32_t Domains(uint32_t domains) const { return domains | (study << 8u); }
        constexpr uint32_t Pack() const { return depth | (second << 8u) | (third << 16u); }
    };

    struct FrameData
    {
        // Row-major 4x4 matrices (column-vector convention: clip = mul(WorldToClip, float4(world, 1)))
        float ClipToRelativeWorld[4][4]; // inverse of the translation-free view-projection
        float EyePosition[3];
        float ScreenGIRange;
        float WorldToClip[4][4];
        float RelativeWorldToPreviousClip[4][4]; // relative to the current eye, projected into the previous frame
        // Offsets from the unjittered projection to raster coordinates in render
        // pixels (+Y down, first sample at 0.5, 0.5), including the host raster origin.
        float Jitter[2];
        float PreviousJitter[2];
        float SunDirection[3];    // unit vector pointing TOWARDS the sun (world Z-up)
        float SunIntensity;
        float SunColor[3];
        float AmbientScale;
        float SkyZenithColor[3];
        float MaxRayDistance;
        float SkyHorizonColor[3];
        float FullRoughness;      // roughness below which receivers trace at full grid
        float AmbientColor[3];
        float GlossCutoff;
        float Wetness;
        float NearClip;
        float FarClip;
        uint32_t FrameIndex;
        uint32_t Flags;           // ReflectionFlags
        uint32_t LightCount;
        uint32_t BlasBudgetMiB;   // fixed for the session, includes persistent buffers for dynamic BLAS
        uint32_t SceneEpoch;     // changes when the game discards all collected scene data
        float NightEmission;     // emission multiplier for night materials
        float GlassRoughness;
        float TargetMs;          // reflection and lighting passes per rendered frame
        float ScreenGIRayLength;
        float EffectPressure;
        float FogDensity;
        float CloudCover;
        float ScreenGIIntensity;
        uint32_t Water;
        float WaterIntensity;
        uint32_t EmissionBandCount; // refreshed even on motion-only frames
        uint32_t WaterTimeMs; // game clock for shoreline foam, formerly padding
        Light Lights[MaxLights];
        TickerData Tickers;
        WindowEmitter Windows[MaxWindows];
        Effects Fx;
        FogCloudTile FogCloud;
        uint32_t LegacyFog;
        float FogLightDensity; // formerly reserved, zero preserves the original light response
        float InteriorFactor;  // 0 = outdoor, 1 = enclosed interior
        float DofFocus;        // 0 = auto far DoF, >0 = cinematic focus distance in meters
        float DofStrength;     // 0..1 cinematic DoF strength
        float PostFxGrade[4];  // desaturation, contrast (0->1.0), bloomScale (0->0.14), fadeAlpha
        float PostFxScreen[4]; // colorTint RGB (0->1.0), vignetteStrength
        MaterialInputs Materials;
        // Optional analytic camera medium. Extinction per metre at Z=0,
        // exponential height falloff, opacity exponent, eye altitude scale.
        float HeightFog[4];
        uint32_t SecondaryDistant[4]; // bit per Far sprite replaced by a camera billboard
        uint32_t Sampling; // CameraSampling flags, zero retains the previous estimator
        uint32_t CameraBudgetMs; // Independent camera GPU target. Zero disables feedback.
    };
    static_assert(offsetof(FrameData, Sampling) + 8 == sizeof(FrameData));

    enum class Status : uint32_t { Waiting, Ready, Unsupported, Failed };
    struct MeshResult
    {
        uint64_t Id;
        uint32_t RequiredBytes; // UINT32_MAX if the mesh cannot be built
        uint32_t Resident;      // 1 if the BLAS is ready, otherwise 0
    };

    // Origins are in grid cells. Zero means unknown, 255 dry, 1..16 index the height table.
    struct WaterGrid
    {
        int32_t x, y;
        uint32_t count;
        // Optional distance in metres above the horizontal plane used for
        // the current raster water guide. Zero keeps older captures valid.
        float eyeHeight;
        float heights[16];
        uint8_t cells[64*64];
    };
    static_assert(sizeof(WaterGrid) == 4176);

    // The existing upscaler request/response events synchronize the entire payload. The game publishes after
    // collecting the previous Evaluate, and the helper reads before answering the next one.
    struct Packet
    {
        uint32_t Signature;
        uint32_t Serial;
        uint32_t GeometryBytes;
        uint32_t TextureBytes;
        uint32_t InstanceCount;
        Status Result;
        uint32_t SeenSerial;
        uint32_t BuiltInstances;
        uint32_t ResidentMeshes;
        uint32_t MeshResultCount;
        uint32_t FrameSerial;
        uint32_t SkippedByBudget;
        uint32_t DynamicCount; // prefix before the immutable world instances
        uint32_t MotionOnly;   // stable membership and bindings, may update poses and texture contents
        MeshResult MeshResults[MaxNewMeshes];
        FrameData Frame;
        EmissiveDraw Emission[MaxEmissiveDraws];
        Instance Instances[MaxInstances];
        uint8_t GeometryData[GeometryCapacity];
        uint8_t TextureData[TextureCapacity];
        uint32_t RecordFrames; // optional bounded recording request, zero disables
        uint32_t RasterDisabled;
        uint32_t ScreenSerial; // last packet with selective screen effects recorded
        uint32_t LocalShadowSerial; // last packet with a recorded local lighting pass
        uint32_t BillboardCount;
        uint32_t DxrGpuUs; // Last completed DXR interval in microseconds, zero if unavailable
        Billboard Billboards[MaxBillboards];
        uint32_t FarHorizonSerial;
        uint32_t FarVertexCount;
        uint32_t FarIndexCount;
        uint32_t SkippedScreenEffects; // Former padding. Zero keeps all requested effects on older helpers.
        FarVertex FarVertices[MaxFarVertices];
        uint32_t FarIndices[MaxFarIndices];
        WaterGrid WaterMap;     // 4 m cells
        WaterGrid NearWaterMap; // optional 1 m cells, unknown falls back to WaterMap
    };
    static_assert(sizeof(FarVertex) == 20);
    static_assert(std::is_standard_layout_v<Packet> && std::is_trivially_copyable_v<Packet>);
    static_assert(sizeof(Geometry) == 24);
    static_assert(sizeof(TextureRecord) == 16);
    static_assert(sizeof(Instance) == 104);
    static_assert(sizeof(Light) == 64);
    static_assert(offsetof(FrameData, Lights) == 384);
    static_assert(sizeof(MeshResult) == 16);
    static_assert(offsetof(Packet, Frame) % 8 == 0);
    static_assert(offsetof(Packet, Instances) % 8 == 0);

    // A backend may reject the list after DXR has recorded its passes.
    // Publish the effect flags and timing only for the submitted list.
    // The host keeps the original packet alive through Publish().
    struct ScreenSubmission
    {
        Packet* packet = nullptr;
        uint32_t serial = 0, gpuUs = 0, activeFlags = 0;
        bool localPass = false;
        // DXR histories sampled on the original pixel grid must restart on
        // resize. The upscaler keeps both grid extents and raster offsets.
        bool rescaledHistory = false;

        constexpr uint32_t TemporalInputFlags() const
        {
            return activeFlags | (rescaledHistory ? ReflectionFlags::HistoryValid : 0u);
        }

        void Publish() const
        {
            if (!packet || !serial || packet->FrameSerial != serial) return;
            namespace F = ReflectionFlags;
            constexpr uint32_t effects = F::Reflections | F::AmbientOcclusion | F::DiffuseGI | F::SunShadows;
            packet->SkippedScreenEffects = packet->Frame.Flags & effects & ~activeFlags;
            packet->DxrGpuUs = gpuUs;
            // Reservoir selection can use the local pass without tracing
            // the outdoor fills that replace host contact shadows.
            if (localPass && (activeFlags & F::LocalShadows))
                std::atomic_ref(packet->LocalShadowSerial).store(serial, std::memory_order_release);
            std::atomic_ref(packet->ScreenSerial).store(serial, std::memory_order_release);
        }
    };
}
