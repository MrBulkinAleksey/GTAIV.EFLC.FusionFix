#pragma once

#include "renderer/scene.hpp"
#include "dxrflags.hlsli"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <vector>

namespace DxrReflections
{
    // Keep all other surface effects when GI history or a GI pipeline is unavailable.
    constexpr uint32_t SurfaceLightingFlags(uint32_t requested, bool haveGiBuffers, bool giPipelineFailed)
    {
        return haveGiBuffers && !giPipelineFailed ? requested : requested & ~RenderScene::ReflectionFlags::DiffuseGI;
    }

    struct ScreenGiCoverage
    {
        float intensity{}, range{}, rayLength{};
        bool operator==(const ScreenGiCoverage&) const = default;
    };

    // Keep the preceding submission with its sample. A change can straddle
    // two timing windows, and query slots need not retire in scene order.
    struct GiCoverageStats
    {
        struct Sample { uint32_t frame, flags, previous; };
        uint32_t traced = 0, mixed = 0, entries = 0, firstEntry = 0;

        void Record(Sample sample)
        {
            namespace F = RenderScene::ReflectionFlags;
            if (!(sample.flags & F::DiffuseGI)) return;
            ++traced;
            if (!(sample.flags & F::ScreenGI)) return;
            ++mixed;
            if (!(sample.flags & F::HistoryValid) ||
                (sample.previous & (F::DiffuseGI | F::ScreenGI)) != F::DiffuseGI) return;
            if (!entries || sample.frame < firstEntry) firstEntry = sample.frame;
            ++entries;
        }
    };

    // Probes and light clusters use world cells. Fog uses an angular grid.
    // Screen histories without a resampling step require equal extents.
    struct LightingHistoryReuse
    {
        bool fixedGrids, pixels;
        constexpr bool Rescaled() const { return fixedGrids && !pixels; }
    };

    constexpr LightingHistoryReuse PlanLightingHistory(uint32_t flags, bool continuous,
        bool sameRaster, uint32_t changedSampling)
    {
        namespace F = RenderScene::ReflectionFlags;
        constexpr uint32_t coverage = F::ScreenAO | F::ScreenGI;
        const bool valid = continuous && (flags & F::HistoryValid) && !(changedSampling & ~coverage);
        return {valid, valid && sameRaster};
    }

    // The host may cover a different share of the same visible paths
    // without changing the set of enabled effects.
    constexpr uint32_t ChangedCoverage(uint32_t current, uint32_t previous,
        ScreenGiCoverage screen, ScreenGiCoverage last)
    {
        namespace F = RenderScene::ReflectionFlags;
        uint32_t changed = (current ^ previous) & (F::ScreenAO | F::ScreenGI);
        if ((current & F::ScreenGI) && screen != last) changed |= F::ScreenGI;
        return changed;
    }

    // Eight R32 words per half-resolution cell. One texture suffices
    // for deferred hits, two allow reconnection across frames.
    constexpr uint32_t GiBufferCount(uint32_t columns, uint32_t rows)
    {
        if (!columns || !rows || columns > 4096u || rows > 8192u) return 0u;
        constexpr uint64_t budget = 160ull * 1024 * 1024;
        const uint64_t bytes = uint64_t(columns) * rows * 32u;
        return bytes > budget ? 0u : (bytes * 2u > budget ? 1u : 2u);
    }

    // Append one packed glossy sample per cell to each history texture.
    // Keep the original reservoir pair if the extra rows exceed its budget.
    constexpr uint32_t GiStorageRows(uint32_t columns, uint32_t rows)
    {
        const auto count = GiBufferCount(columns,rows);
        if (!count) return 0u;
        const auto height = rows*2u + (rows+3u)/4u;
        return count == 2u && height <= 16384u && uint64_t(columns)*height*32u <= (160ull << 20)
            ? height : rows*2u;
    }

    constexpr uint32_t DiffuseHistoryMode(bool enabled, bool valid, uint32_t changed, bool havePair = true)
    {
        if (!enabled) return 0u;
        if (!havePair) return RasterGiHitsOnly;
        return valid && !(changed & RenderScene::ReflectionFlags::ScreenGI) ? RasterGiReuse : RasterGiSeed;
    }

    struct LocalShadowWork
    {
        bool dispatch = false;
        bool reservoirs = false;
    };

    // LocalOcclusion ranks two lamps directly. Only the remaining lamps can
    // enter ResampleLocalShadow. Window fills have a separate visibility test.
    inline LocalShadowWork PlanLocalShadows(uint32_t flags, const RenderScene::Light* lights, uint32_t count)
    {
        namespace F = RenderScene::ReflectionFlags;
        namespace L = RenderScene::LightFlags;
        LocalShadowWork work;
        if (!(flags & (F::LocalShadows | F::Reservoirs))) return work;
        uint32_t ranked = 0;
        for (uint32_t i = 0; i < count; ++i)
        {
            const auto kind = lights[i].Flags;
            if (!PrimaryShadowLight(kind)) continue;
            const bool window = (flags & F::LocalShadows) && (kind & (L::Window | L::OutdoorFill));
            const bool roomFill = (flags & F::LocalShadows) && (kind & L::OccludeFill) && !(kind & L::Window);
            if (!window && !roomFill && (kind & L::Fill)) continue;
            work.dispatch = true;
            if (!(flags & F::Reservoirs)) break;
            if (!window && ++ranked > 2)
            {
                work.reservoirs = true;
                break;
            }
        }
        return work;
    }

    // Warm the requested pipelines even before their first eligible lamp.
    constexpr uint32_t SurfaceShadowPasses(uint32_t flags, float sunIntensity, bool haveLocal = true)
    {
        namespace F = RenderScene::ReflectionFlags;
        return ((flags & F::SunShadows) && sunIntensity > 0.f ? SunShadowPass : 0u) |
            (haveLocal && (flags & (F::LocalShadows | F::Reservoirs)) ? LocalShadowPass : 0u);
    }

    // Window fill indices are one-based. A missing texture leaves a hole
    // in the original pane array. Use the same slot as EvaluateStorefront.
    inline bool NeedsStorefrontEmission(uint32_t flags, const RenderScene::Light* lights, uint32_t count,
        const RenderScene::WindowEmitter (&windows)[RenderScene::MaxWindows])
    {
        namespace F = RenderScene::ReflectionFlags;
        namespace L = RenderScene::LightFlags;
        constexpr auto required = F::LocalShadows | F::HasDiffuse | F::Emissive | F::HasEmissive;
        if ((flags & required) != required) return false;
        for (uint32_t i = 0; i < count; ++i)
        {
            const auto& light = lights[i];
            if ((light.Flags & (L::Window | L::OutdoorFill | L::Emergency)) != L::Window) continue;
            const float slot = light.Pad[1];
            if (!(slot >= 1.f && slot < float(RenderScene::MaxWindows + 1u))) continue;
            const auto& pane = windows[uint32_t(slot) - 1u];
            if (pane.TextureSlot && pane.Strength > 0.f) return true;
        }
        return false;
    }

    inline uint32_t QuantizeLighting(float value)
    {
        return std::isfinite(value) ? uint32_t(int(std::clamp(value,-10000.f,10000.f)*32.f)) : 0u;
    }

    inline uint32_t MovingCasterKey(const RenderScene::Instance& instance)
    {
        using RenderScene::MixSceneWord;
        uint32_t key = MixSceneWord(instance.Owner,uint32_t(instance.Id));
        key = MixSceneWord(key,uint32_t(instance.Id >> 32u));
        auto mix = [&](float value) {
            key = MixSceneWord(key,std::bit_cast<uint32_t>(std::floor(value)));
        };
        for (const auto& row : instance.Transform)
        {
            mix(row[3]*4.f);
            for (int k = 0; k < 3; ++k) mix(row[k]*8.f+0.5f);
        }
        // A stationary placement can change its finish or texture bindings.
        // Ignore camera visibility, camera albedo and water contact metadata.
        constexpr uint32_t cameraBits = (1u << 24) | (1u << 28);
        key = MixSceneWord(key,instance.AlbedoRgb8 & ~cameraBits);
        // Controlled emitters are remapped by owner in EmissionControls.
        // Their control and draw row numbers can change with packet order.
        const bool controlled = (instance.Flags & RenderScene::InstanceFlags::ControlledEmitter) != 0;
        const uint32_t flags = instance.Flags & ~RenderScene::InstanceFlags::ArticulatedPart;
        key = MixSceneWord(key,controlled ? flags & 0x00ffffffu : flags);
        key = MixSceneWord(key,instance.DiffuseTextureSlot);
        key = MixSceneWord(key,controlled ? instance.MaterialSlots & 0xffffu : instance.MaterialSlots);
        key = MixSceneWord(key,instance.Reserved);
        key = MixSceneWord(key,instance.Surface);
        key = MixSceneWord(key,instance.Layers);
        key = MixSceneWord(key,instance.Tint);
        if (!(instance.Flags & RenderScene::InstanceFlags::DynamicRigid))
            key = MixSceneWord(key,instance.Damage);
        return key ^ (key >> 16u);
    }

    // A replacement upload can keep the same slot number. Track missing
    // textures too so the first successful upload changes the cell key.
    inline uint32_t CasterTextureKey(uint32_t key, const RenderScene::Instance& instance, auto version)
    {
        const auto track = [&](uint32_t slot) {
            if (slot && slot <= RenderScene::MaxTextureSlots)
                key = RenderScene::MixSceneWord(key,version(slot-1));
        };
        track(instance.DiffuseTextureSlot);
        if (instance.MaterialSlots && !(instance.Flags & RenderScene::InstanceFlags::Emissive))
        {
            track(instance.MaterialSlots & 65535u);
            track(instance.MaterialSlots >> 16);
        }
        if (instance.Layers)
        {
            track(instance.Layers & 65535u);
            track(instance.Layers >> 16);
        }
        if (instance.Damage && !(instance.Flags & RenderScene::InstanceFlags::DynamicRigid))
            track(instance.Damage & 65535u);
        return key;
    }

    inline uint32_t StaticCasterKey(const RenderScene::Instance& instance)
    {
        uint32_t key = 2166136261u;
        for (auto word : std::bit_cast<std::array<uint32_t,sizeof(instance)/4>>(instance))
            key = RenderScene::MixSceneWord(key,word);
        return key;
    }

    struct StaticCasterKeys
    {
        uint32_t geometry, lighting;
    };

    // Opaque texture uploads change reflected light without moving blockers.
    // For candidate hits a replacement can also change the accepted surface.
    inline StaticCasterKeys StaticCasterRevisions(const RenderScene::Instance& instance,
        bool nonOpaqueMesh, auto version)
    {
        namespace I = RenderScene::InstanceFlags;
        const bool textureCoverage = nonOpaqueMesh || (instance.Flags & (I::ThinTransmissive | I::ThinGlass)) ||
            (instance.Surface & RenderScene::SurfaceFlags::LodTransition);
        const auto placement = StaticCasterKey(instance);
        const auto lighting = CasterTextureKey(placement,instance,version);
        return {textureCoverage ? lighting : placement, lighting};
    }

    struct StaticCasterCells
    {
        uint32_t geometry[256], lighting[256];
    };

    // ShadeHit reads the screen cache for water even without world
    // reflections. Glass only queries the adaptive distant cache.
    constexpr bool NeedsLightingKeys(uint32_t flags, bool adaptiveGlass, uint32_t water, float waterIntensity)
    {
        namespace F = RenderScene::ReflectionFlags;
        return (flags & (F::Reflections | F::DiffuseGI | F::Probes)) || adaptiveGlass ||
            RenderScene::WaterFlags::Reflects(water,waterIntensity);
    }

    // Include the environment sampled by probe misses and off-screen
    // specular lighting. Ignore small changes within a quantization step.
    // Use the effective pass flags after optional inputs and pipelines fall back.
    inline uint32_t LightingEpoch(const RenderScene::FrameData& frame, uint32_t flags, uint32_t quality, bool quartic = false)
    {
        namespace F = RenderScene::ReflectionFlags;
        uint32_t key = quality * 0x9e3779b9u;
        if (quartic) key ^= QuarticLights;
        key = RenderScene::MixSceneWord(key,flags & (F::Probes | F::Emissive | F::HasGlassSceneColor));
        const auto mix = [&](float value) { key = RenderScene::MixSceneWord(key,QuantizeLighting(value)); };
        mix(frame.SunIntensity);
        mix(frame.AmbientScale);
        for (int i = 0; i < 3; ++i)
        {
            mix(frame.SunDirection[i]);
            mix(frame.SunColor[i]);
            mix(frame.AmbientColor[i]);
            mix(frame.Fx.AmbientWeights()[i]);
            mix(frame.SkyHorizonColor[i]);
            mix(frame.SkyZenithColor[i]);
        }
        mix(frame.Wetness);
        mix(frame.NightEmission);
        mix(std::clamp(frame.InteriorFactor,0.f,1.f));
        // The ambient average cannot distinguish opposite changes to the
        // two hemisphere terms used by RebuiltLight on world and paint hits.
        const auto& paint = frame.Fx.Paint;
        if (!(paint.Valid > 0.f)) return key;
        key = RenderScene::MixSceneWord(key,1u);
        for (int i = 0; i < 3; ++i)
        {
            mix(paint.Ambient[i]);
            mix(paint.Hemisphere[i]);
        }
        if (!(frame.SunIntensity > 0.f)) return key;
        mix(paint.DiffuseScale);
        mix(paint.DiffuseBias);
        mix(paint.SpecularScale);
        if (paint.SpecularScale > 0.f && paint.SunGGX > 0.f)
        {
            mix(paint.SunGGX);
            mix(paint.Gain);
            mix(paint.Fresnel);
            mix(paint.StretchSquared);
            mix(paint.Peak);
        }
        return key;
    }

    // Match LightHistory for shape changes. Quantizing inverse metres at
    // 1/32 would give every light beyond 32 m the same radius code.
    inline uint32_t LightCellKey(const RenderScene::Light& light)
    {
        namespace F = RenderScene::LightFlags;
        uint32_t key = light.Flags & ~F::VolumeMask;
        auto mix = [&](float value) { key = RenderScene::MixSceneWord(key,std::bit_cast<uint32_t>(value)); };
        mix(light.InverseRadius);
        mix(light.HalfSpacing);
        mix(light.InnerCos);
        mix(light.OuterCos);
        if (light.Flags & F::Window)
        {
            mix(light.Pad[0]); // vertical half-height
            mix(light.Pad[1]); // associated pane, zero for shadow only
        }
        else if (light.Pad[0] < 0.f || ((light.Flags & F::Fill) && UsesSpotCone(light.Flags,light.Pad[0])))
            mix(light.Pad[0]); // direct visibility response or spot fill slope
        for (int j = 0; j < 3; ++j)
            key = key * 16777619u + QuantizeLighting(light.Position[j]) + QuantizeLighting(light.Color[j]) * 257u +
                QuantizeLighting(light.Direction[j]) * 65537u;
        return (key ^ (key >> 16u)) * 0x85ebca6bu;
    }

    // BuildLightGrid stores membership and shadow eligibility, never RGB.
    // Sparse masks use only geometry. ClusterLeafMask also rejects a dense
    // tree leaf when none of its lamps has positive power.
    inline uint64_t LightGridKey(const RenderScene::Light* lights, uint32_t count,
        uint32_t quality, uint32_t disabled, bool useTree, bool quartic = false)
    {
        namespace F = RenderScene::LightFlags;
        static_assert(DisableSparseLights == RenderScene::PerfDisable::SparseLights);
        uint64_t key = 14695981039346656037ull ^ count;
        auto mix = [&](uint32_t word) { key = (key ^ word) * 1099511628211ull; };
        mix(quality & (DisableClusterCulling | DisableWorldBlockers));
        mix(disabled & DisableSparseLights);
        mix(quartic ? QuarticLights : 0u);
        const bool dense = useTree && !(disabled & DisableSparseLights);
        const bool refine = !(quality & DisableClusterCulling);
        for (uint32_t i = 0; i < count; ++i)
        {
            const auto& l = lights[i];
            // Only range, cone and primary-shadow selection affect these
            // masks. LightCellKey still tracks the full shading response.
            uint32_t flags = l.Flags & (F::Spot | F::Fill | F::Window | F::OutdoorFill | F::OccludeFill | F::WrappedFill | F::Emergency);
            // Volume gain only multiplies leaf power by a positive factor.
            if (dense && (l.Color[0] > 0.f || l.Color[1] > 0.f || l.Color[2] > 0.f))
                flags |= 0x80000000u;
            const bool cone = ClusterUsesCone(flags,l.Pad[0],l.OuterCos,refine);
            if (cone) flags |= 0x40000000u;
            mix(flags);
            for (float v : l.Position) mix(std::bit_cast<uint32_t>(v));
            mix(std::bit_cast<uint32_t>(l.InverseRadius));
            mix(std::bit_cast<uint32_t>(l.HalfSpacing));
            if (cone)
            {
                for (float v : l.Direction) mix(std::bit_cast<uint32_t>(v));
                mix(std::bit_cast<uint32_t>(l.OuterCos));
            }
        }
        return key;
    }

    enum class GridWork : uint8_t { Off, Reset, Changed, Height, Reuse, ReuseBand };

    // Attribute a build to height only when all other inputs could be reused.
    inline GridWork PlanLightGrid(bool retain, uint64_t previous, uint64_t current, float anchorZ, float eyeZ)
    {
        if (!retain || !previous) return GridWork::Reset;
        if (previous != current) return GridWork::Changed;
        if (anchorZ == eyeZ) return GridWork::Reuse;
        return ClusterHeight(anchorZ) == ClusterHeight(eyeZ) ? GridWork::ReuseBand : GridWork::Height;
    }

    constexpr bool ReusesLightGrid(GridWork work)
    {
        return work == GridWork::Reuse || work == GridWork::ReuseBand;
    }

    // Pair each indirect water dispatch with its own tile count. A dry
    // dispatch can still include queue dependencies and transition costs.
    struct WaterTileStats
    {
        uint32_t dry{}, wet{};
        uint64_t tiles{};
        double dryMs{}, wetMs{};

        constexpr void Record(uint32_t count, double ms)
        {
            if (count)
            {
                ++wet;
                tiles += count;
                wetMs += ms;
            }
            else
            {
                ++dry;
                dryMs += ms;
            }
        }

        constexpr double MeanTiles() const { return wet ? double(tiles) / wet : 0.0; }
        constexpr double MeanWetMs() const { return wet ? wetMs / wet : 0.0; }
        constexpr double MeanDryMs() const { return dry ? dryMs / dry : 0.0; }
    };

    struct LightGridStats
    {
        uint32_t resets{}, changed{}, height{}, reused{}, band{};

        constexpr void Record(GridWork work)
        {
            resets += work == GridWork::Reset;
            changed += work == GridWork::Changed;
            height += work == GridWork::Height;
            reused += ReusesLightGrid(work);
            band += work == GridWork::ReuseBand;
        }

        constexpr uint32_t Builds() const { return resets + changed + height; }
    };

    // A window can emit independently of any matching native fill. Include
    // its geometry, intensity and texture mapping only in the cells it covers.
    inline uint32_t WindowCellKey(const RenderScene::WindowEmitter& window)
    {
        uint32_t key = 2166136261u;
        for (uint32_t word : std::bit_cast<std::array<uint32_t,12>>(window))
            key = RenderScene::MixSceneWord(key,word);
        return key ^ (key >> 16u);
    }

    // Measure to the closest point of the square. A centre distance
    // expanded by the half-diagonal also accepts unreachable edge cells.
    inline bool TouchesLightCell(float dx, float dy, float halfWidth, float reach)
    {
        dx = (std::max)(0.f,std::abs(dx)-halfWidth);
        dy = (std::max)(0.f,std::abs(dy)-halfWidth);
        return dx*dx + dy*dy <= reach*reach;
    }

    // History uses the surface position. Rays can start up to 10 cm
    // along its normal at the 100 m lighting limit.
    inline constexpr float DiffuseHistoryReach = EmitterReach + 0.125f;

    // Surface history and probe depth moments have different ray lengths.
    // Probe origins occupy the first and middle coordinates of each tile.
    template<bool Probes = false>
    inline void AddCasterCells(uint32_t (&keys)[256], float left, float bottom, float right, float top, uint32_t key)
    {
        constexpr float reach = Probes ? ProbeRayReach : DiffuseHistoryReach;
        if constexpr (Probes)
        {
            left -= ProbeGeometryInset;
            right -= ProbeGeometryInset;
            bottom -= ProbeGeometryInset;
            top -= ProbeGeometryInset;
            constexpr float last = 15.f*ProbeGeometryStep + ProbeSpacing;
            if (right < -reach || top < -reach || left > last+reach || bottom > last+reach) return;
        }
        // Clip before conversion so entirely off-grid bounds produce no cells.
        const auto cell = [](float edge) {
            constexpr float step = Probes ? ProbeGeometryStep : 24.f;
            return int(std::clamp(std::floor(edge/step),-1.f,16.f));
        };
        const int x0 = (std::max)(0,cell(left-reach));
        const int y0 = (std::max)(0,cell(bottom-reach));
        const int x1 = (std::min)(15,cell(right+reach));
        const int y1 = (std::min)(15,cell(top+reach));
        const auto gap = [](int tile, float lo, float hi) {
            const float start = tile*ProbeGeometryStep;
            return (std::max)(0.f,(std::max)(start-hi,lo-(start+ProbeSpacing)));
        };
        for (int y = y0; y <= y1; ++y)
        {
            const float dy = Probes ? gap(y,bottom,top) : 0.f;
            const float remaining = reach*reach - dy*dy;
            for (int x = x0; x <= x1; ++x)
            {
                const float dx = Probes ? gap(x,left,right) : 0.f;
                if (dx*dx > remaining) continue;
                keys[y*16+x] += key;
            }
        }
    }

    // SampleEmitter's 32x32 grid and SampleSignBounds' 16x16 grid
    // share a centre. Rectangular proposals store a negative radius.
    template<int Width, int Step, class Visit>
    inline void VisitEmitterCells(const float* center, const float* grid, float radius, Visit visit)
    {
        constexpr float inset = 0.5f * (16*24 - Width*Step);
        const float reach = DiffuseHistoryReach + std::abs(radius);
        const float cx = center[0] - grid[0] - inset;
        const float cy = center[1] - grid[1] - inset;
        const int x0 = (std::max)(0, int(std::floor((cx-reach)/Step)));
        const int x1 = (std::min)(Width-1, int(std::floor((cx+reach)/Step)));
        const int y0 = (std::max)(0, int(std::floor((cy-reach)/Step)));
        const int y1 = (std::min)(Width-1, int(std::floor((cy+reach)/Step)));
        for (int y = y0; y <= y1; ++y)
            for (int x = x0; x <= x1; ++x)
            {
                const float dx = cx - 0.5f*Step - x*Step;
                const float dy = cy - 0.5f*Step - y*Step;
                if (TouchesLightCell(dx,dy,0.5f*Step,reach))
                    visit(y*Width+x,dx*dx + dy*dy);
            }
    }

    // Round the last nonzero distance up for both falloff curves.
    // Paired sources can shift horizontally in either direction.
    struct LightBounds
    {
        float reach, offset;

        explicit LightBounds(const RenderScene::Light& lamp, bool refine = true, bool quartic = false)
        {
            const bool spot = (lamp.Flags & RenderScene::LightFlags::Spot) != 0;
            const float radius = lamp.InverseRadius > 0.f ? 1.f / lamp.InverseRadius : 1e20f;
            reach = QuarticLight(lamp.Flags,quartic) ? 0.662f * radius :
                (ShortLightBounds(lamp.Flags,refine) ? 0.651f * radius : radius);
            offset = spot ? (std::max)(0.f,lamp.HalfSpacing) : 0.f;
        }

        float Horizontal() const { return reach + offset + 0.05f; }

        // Distances from the centre of a 24 m mask cell. Include tangent
        // cells to tolerate rounding between the CPU and shader grids.
        bool TouchesCell(float dx, float dy) const
        {
            return TouchesLightCell(dx,dy,12.f,Horizontal());
        }
    };

    // A conservative radial interval for every lamp along all view rays.
    // Intersect the range sphere with a sphere enclosing the finite cone.
    // Horizontal aperture offsets expand both bounds by the same amount.
    struct FogDepthMasks
    {
        uint32_t words[32][8]{};

        void Add(uint32_t index, const RenderScene::Light& lamp, const LightBounds& bounds,
            const float* eye, uint32_t slices)
        {
            if (index >= RenderScene::MaxLights || !slices || slices > 32u) return;
            const float x = lamp.Position[0]-eye[0], y = lamp.Position[1]-eye[1], z = lamp.Position[2]-eye[2];
            const float distance = std::sqrt(x*x+y*y+z*z);
            const float margin = bounds.offset + 0.1f;
            float lo = distance-bounds.reach-margin, hi = distance+bounds.reach+margin;
            if (lo > 96.f) return;
            if (ClusterUsesCone(lamp.Flags,lamp.Pad[0],lamp.OuterCos,true) && bounds.reach < 4096.f)
            {
                const auto* d = lamp.Direction;
                const float length = std::sqrt(d[0]*d[0]+d[1]*d[1]+d[2]*d[2]);
                if (length > 1e-4f)
                {
                    const float cosine = (std::min)(lamp.OuterCos/length,1.f);
                    // At narrow angles the sphere must also contain the apex.
                    const float shift = bounds.reach * (cosine > 0.70710678f ? 0.5f/cosine : cosine);
                    const float reach = (std::max)(shift,bounds.reach*std::sqrt(1.f-cosine*cosine)) + margin;
                    const float offset = shift/length;
                    const float a = x+offset*d[0], b = y+offset*d[1], c = z+offset*d[2];
                    const float centre = std::sqrt(a*a+b*b+c*c);
                    lo = (std::max)(lo,centre-reach);
                    hi = (std::min)(hi,centre+reach);
                }
            }
            // IntegrateFog samples the midpoint of quadratic slice endpoints.
            const float scale = 48.f / float(slices*slices);
            for (uint32_t k = 0; k < slices; ++k)
            {
                const float depth = scale * float(k*k + (k+1u)*(k+1u));
                if (depth > hi) break;
                if (depth >= lo) words[k][index/32u] |= 1u << (index%32u);
            }
        }
    };
    static_assert(sizeof(FogDepthMasks) == 1024);

    // One byte per XY cell, packed four per shader scalar. Build these
    // alongside the individual masks while each light's bounds are known.
    struct LightCellWords
    {
        static_assert(RenderScene::MaxLights == 256);
        uint32_t packed[64]{};

        void Add(uint32_t cell, uint32_t light)
        {
            packed[cell >> 2u] |= 1u << (8u * (cell & 3u) + (light >> 5u));
        }
    };
    static_assert(sizeof(LightCellWords) == 256);

    // Balanced tree over at most 256 lights. Keep the original indices
    // intact for history and lens tags. Each leaf holds up to four indices.
    struct LightTree
    {
        struct Node { float lo[3], power, hi[3], inverseRadius; };
        Node nodes[128]{};
        uint32_t ids[256]{}, dense[8]{};

        void Build(const RenderScene::Light* lights, uint32_t lightCount, const uint32_t (&masks)[256][8])
        {
            for (unsigned i = 0; i < lightCount; ++i) ids[i] = i;
            const unsigned words = (lightCount + 31u) / 32u;
            for (auto& mask : dense) mask = 0;
            for (unsigned i = 0; i < 256; ++i)
            {
                unsigned count = 0;
                for (unsigned word = 0; word < words && count <= 48; ++word)
                    count += std::popcount(masks[i][word]);
                if (count > 48) dense[i / 32] |= 1u << (i % 32);
            }
            Split(lights,lightCount,1,0,64);
        }

    private:
        void Split(const RenderScene::Light* lights, uint32_t lightCount, unsigned node, unsigned leaf, unsigned span)
        {
            // Derive boundaries from the same rational fractions as the GPU
            // even when the light count is not a power of two.
            const unsigned first = leaf * lightCount / 64;
            const unsigned end = (leaf + span) * lightCount / 64;
            auto& box = nodes[node];
            for (unsigned j = first; j < end; ++j)
            {
                const auto& l = lights[ids[j]];
                const float offset = LightBounds(l).offset;
                for (unsigned k = 0; k < 3; ++k)
                {
                    const float margin = k < 2 ? offset : 0.f;
                    const float lo = l.Position[k] - margin, hi = l.Position[k] + margin;
                    box.lo[k] = first == j ? lo : (std::min)(box.lo[k],lo);
                    box.hi[k] = first == j ? hi : (std::max)(box.hi[k],hi);
                }
            }
            // Only the position bounds choose a split. Evaluate the light
            // strength and reach once per lamp, then reduce over the children.
            if (node >= 64)
            {
                box.power = 0.f;
                box.inverseRadius = 1e20f;
                for (unsigned j = first; j < end; ++j)
                {
                    const auto& l = lights[ids[j]];
                    // The two projected lobes overlap. Each exponential and
                    // the cutoff are at most one, but their blend can exceed one.
                    constexpr auto beam = LightFlagSpot | LightFlagAsymmetricBeam;
                    float fogBound = 1.f + RenderScene::LightFlags::VolumeGain(l.Flags);
                    if ((l.Flags & beam) == beam) fogBound *= BeamWeight(1.f,2.f);
                    for (float channel : l.Color)
                        box.power = (std::max)(box.power,channel * fogBound);
                    box.inverseRadius = (std::min)(box.inverseRadius,std::abs(l.InverseRadius));
                }
                return;
            }
            unsigned axis = 0;
            for (unsigned k = 1; k < 3; ++k)
                if (box.hi[k]-box.lo[k] > box.hi[axis]-box.lo[axis]) axis = k;
            const unsigned mid = (leaf + span / 2) * lightCount / 64;
            std::nth_element(ids + first, ids + mid, ids + end, [&](unsigned a, unsigned b) {
                const float x = lights[a].Position[axis], y = lights[b].Position[axis];
                return x < y || (x == y && a < b);
            });
            Split(lights,lightCount,2 * node,leaf,span / 2);
            Split(lights,lightCount,2 * node + 1,leaf + span / 2,span / 2);
            const auto& left = nodes[2 * node];
            const auto& right = nodes[2 * node + 1];
            box.power = (std::max)(left.power,right.power);
            box.inverseRadius = (std::min)(left.inverseRadius,right.inverseRadius);
        }
    };
    static_assert(sizeof(LightTree) == 5152 && RenderScene::MaxLights == 256);

    // Match HLSL round-to-even at the exact eighths produced by RayPressure.
    // The integrator, full-resolution resolve and next frame all use this count.
    constexpr uint32_t FogSliceCount(float pressure)
    {
        if (pressure >= 0.875f) return 16u;
        if (pressure > 0.625f) return 20u;
        if (pressure >= 0.375f) return 24u;
        return pressure > 0.125f ? 28u : 32u;
    }

    // Copy only unfaded samples. Leave a metre for receiver rotation
    // and depth tolerance, even when the previous camera was farther away.
    inline float LightingReuseDistance(float pressure, float previousPressure, float travelSquared)
    {
        const float previous = LightingFadeStart(previousPressure) - std::sqrt(travelSquared);
        return std::clamp((std::min)(previous,LightingFadeStart(pressure)) - 1.f,0.f,50.f);
    }

    // Sparse cells index the submission, dense cells index the tree permutation.
    struct ShadowLightMasks
    {
        static_assert(RenderScene::MaxLights == 256);
        uint32_t sparse[8]{}, dense[8]{};
        uint32_t occupied[8]{};

        void Build(const RenderScene::Light* lights, uint32_t count, const uint32_t* order,
            const uint32_t (*cells)[8] = nullptr)
        {
            *this = {};
            for (uint32_t i = 0; i < count; ++i)
            {
                const uint32_t bit = 1u << (i & 31u);
                if (PrimaryShadowLight(lights[i].Flags)) sparse[i >> 5] |= bit;
                if (order && PrimaryShadowLight(lights[order[i]].Flags)) dense[i >> 5] |= bit;
            }
            // These cells always use submission order, even where a later
            // cluster lookup walks a dense tree. Include matched window fills.
            if (!cells || !count) return;
            const uint32_t words = (count+31u)/32u;
            for (uint32_t i = 0; i < 256; ++i)
                for (uint32_t w = 0; w < words; ++w)
                    if (cells[i][w] & sparse[w])
                    {
                        occupied[i >> 5u] |= 1u << (i & 31u);
                        break;
                    }
        }
    };
    static_assert(sizeof(ShadowLightMasks) == 96 && offsetof(ShadowLightMasks,occupied) == 64);

    // Eight leaves in the same order as the dense cluster masks. Keep
    // special emitters outside the proposal so they are visited exactly once.
    struct LightProposal
    {
        struct Node { float lo[3], power, hi[3], inverseRadius; };
        Node nodes[8]{};
        uint32_t masks[8]{};

        void Add(uint32_t slot, const RenderScene::Light& l)
        {
            using namespace RenderScene::LightFlags;
            if ((l.Flags & (Fill | MovingSource | Emergency | FixedSource)) ||
                (l.HalfSpacing > 0.f && (l.Flags & Spot))) return;
            auto& mask = masks[slot/32];
            auto& box = nodes[slot/32];
            for (unsigned k=0; k<3; ++k)
            {
                box.lo[k] = mask ? (std::min)(box.lo[k],l.Position[k]) : l.Position[k];
                box.hi[k] = mask ? (std::max)(box.hi[k],l.Position[k]) : l.Position[k];
            }
            box.power += (std::max)({0.f,l.Color[0],l.Color[1],l.Color[2]});
            box.inverseRadius = mask ? (std::min)(box.inverseRadius,l.InverseRadius) : l.InverseRadius;
            mask |= 1u << (slot%32);
        }
    };
    static_assert(sizeof(LightProposal) == 288);

    // One bit per height interval, relative to a snapped origin. An empty
    // cell can demote a shadow-map request but never suppress a fog light,
    // a ray hit, a water surface or an imported effect outside the grid.
    struct ReceiverVolume
    {
        float origin[3]{};
        uint32_t layers[32][32]{};
        bool valid = false;

        void Begin(const float* eye)
        {
            for (int a=0;a<3;++a) origin[a] = std::floor(eye[a]/8.f)*8.f-128.f;
            std::memset(layers,0,sizeof(layers));
            valid = true;
        }

        int Cell(int a,float p) const
        {
            return int(std::clamp(std::floor((p-origin[a])/8.f),-1.f,32.f));
        }

        static uint32_t Range(int lo,int hi)
        {
            return (0xffffffffu << lo) & (0xffffffffu >> (31-hi));
        }

        void Add(const float* low,const float* high)
        {
            int lo[3],hi[3];
            for (int a=0;a<3;++a)
            {
                if (!std::isfinite(low[a]) || !std::isfinite(high[a]) || high[a]<low[a])
                { valid=false; return; }
                lo[a]=(std::max)(0,Cell(a,low[a]-0.1f));
                hi[a]=(std::min)(31,Cell(a,high[a]+0.1f));
                if (lo[a]>hi[a]) return;
            }
            const auto mask=Range(lo[2],hi[2]);
            for (int y=lo[1];y<=hi[1];++y)
                for (int x=lo[0];x<=hi[0];++x) layers[y][x]|=mask;
        }

        bool Reaches(const float* pos,float radius) const
        {
            if (!valid || !(radius>0.f && radius<128.f)) return true;
            int lo[3],hi[3];
            for (int a=0;a<3;++a)
            {
                if (!std::isfinite(pos[a])) return true;
                lo[a]=Cell(a,pos[a]-radius);
                hi[a]=Cell(a,pos[a]+radius);
                if (lo[a]<0 || hi[a]>31) return true;
            }
            const auto mask=Range(lo[2],hi[2]);
            for (int y=lo[1];y<=hi[1];++y)
                for (int x=lo[0];x<=hi[0];++x)
                    if (layers[y][x]&mask) return true;
            return false;
        }
    };

    // Mirrors the end of b1. Coarse XY tiles use the original light order.
    struct HeightMasks
    {
        uint32_t rows[64][12]{};

        void Add(float relativeZ,float radius,unsigned group,unsigned id)
        {
            if (!std::isfinite(relativeZ) || !(radius>=0.f)) return;
            auto cell=[](float d) { return int(std::clamp(std::floor(d*0.25f+32.f),-1.f,64.f)); };
            int lo=(std::max)(0,cell(relativeZ-radius-0.1f));
            int hi=(std::min)(63,cell(relativeZ+radius+0.1f));
            for (int z=lo;z<=hi;++z) rows[z][group+id/32]|=1u<<(id&31);
        }
    };
    static_assert(sizeof(HeightMasks)==3072);

    struct LightDemand
    {
        struct Entry { RenderScene::Light light; float weight; uint32_t tests=0; };
        std::vector<Entry> previous;
        uint32_t epoch=0,frame=0,mode=0;

        float Weight(const RenderScene::Light& source,uint32_t current,uint32_t generation,unsigned level=0) const
        {
            if (generation!=epoch || current-frame>120u) return 1.f;
            for (const auto& entry:previous)
            {
                const auto& l=entry.light;
                if (l.Flags==source.Flags && l.InverseRadius==source.InverseRadius &&
                    !std::memcmp(l.Position,source.Position,sizeof(l.Position)) &&
                    !std::memcmp(l.Direction,source.Direction,sizeof(l.Direction)))
                {
                    // Include ray fallbacks in demand so an evicted source can
                    // return at the next census without requiring a map hit.
                    if (level>=3 && entry.tests < (level>=6 ? 2048u : 512u)) return 0.f;
                    return entry.weight;
                }
            }
            return 1.f;
        }

        // Bound the influence of prior observations. Unseen lights can still
        // enter the atlas and all unselected lights retain ray visibility.
        static float Score(unsigned mapped,unsigned rays,bool refreshed,float refreshMs=0.f)
        {
            const float tests=float(mapped)+float(rays);
            const float weight=std::sqrt((tests+4096.f)/65536.f);
            // Include the measured cost of all six faces, with a bounded
            // penalty so one transient stall cannot evict a busy light.
            const float cost=refreshed ? 0.25f+std::clamp(refreshMs,0.f,0.75f) : 0.f;
            return std::clamp(weight/(1.f+cost),0.25f,4.f);
        }
    };
}
