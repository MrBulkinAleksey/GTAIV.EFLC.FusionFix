bool HasFlashShadows()
{
    return (passOptions.w & HasFlashResolve) != 0u;
}

uint FlashWordMask(float3 relativePos, float distanceToEye, out uint cellBase)
{
    cellBase = ~0u;
    if (!HasFlashShadows() || distanceToEye >= LightingRange(budgetPressure)) return 0u;
    const LightIterator grid = LocateLights(EyePosition() + relativePos);
    if (!grid.inGrid) return flashWords;
    cellBase = grid.cellBase;
    // This byte is built alongside the exact light masks.
    uint cell = grid.cellBase >> 1u;
    return (windowMasks[cell >> 2u][cell & 3u] >> 16u) & 255u;
}

// The native HDR buffer already contains the flashes. Estimate their share per
// channel and remove only the blocked fraction, outside the temporal filter.
float3 FlashShadow(float3 relativePos, float distanceToEye, float3 n, float3 tint, float3 source,
    float3 headroom, uint words, uint cellBase)
{
    const float3 position = EyePosition() + relativePos;
    const float fade = LightingFade(distanceToEye);
    if (fade <= 0.0) return 0.0;
    const float3 origin = EyePosition() + RelativeLightingOrigin(relativePos,n,distanceToEye);
    float3 incident = 0.0, blocked = 0.0;
    [loop]
    while (words != 0u)
    {
        const uint word = firstbitlow(words);
        words &= words - 1u;
        uint mask = flashMasks[word >> 2][word & 3u];
        if (cellBase != ~0u) mask &= lightMasks[cellBase + (word >> 2)][word & 3u];
        [loop]
        while (mask != 0u)
        {
            const LocalLight lamp = lights[word * 32u + firstbitlow(mask)];
            mask &= mask - 1u;
            const float power = LampPower(lamp, position, n);
            if (power < 0.002) continue;
            const float3 radiance = lamp.color * (power / RadiancePeak(lamp.color));
            incident += radiance;
            if (BlockedPower(origin, lamp.position, power) > 0.0) blocked += radiance;
        }
    }
    if (!any(blocked > 0.0)) return 0.0;

    // The native pass may already have shadowed the flash. Total direct light
    // alone lets a second subtraction turn grey pavement cyan or green.
    // Estimate background illumination from channels the flash barely affects.
    // The fallback tint comes from the lit frame itself and cannot undo albedo.
    const float3 albedo = (flags & FlagHasDiffuse) ? max(tint, 0.04) : float3(1.0, 1.0, 1.0);
    const float3 illumination = max(0.0, source) / albedo;
    const float white = min(incident.r, min(incident.g, incident.b));
    const float3 chroma = incident - white;
    const float3 relative = chroma / max(RadiancePeak(chroma), 1e-6);
    const float3 reference = 1.0 - smoothstep(0.10, 0.65, relative);
    const float background = RadiancePeak(illumination * reference);
    const float3 excess = max(0.0, illumination - background);

    // Keep the original bounds for neutral light. Cap the coloured part
    // before sharing it between visible and occluded flashes of each colour.
    const float3 available = min(tint * incident, tint * white + albedo * excess);
    return min(available, headroom) * (blocked / max(incident, 1e-6)) * fade;
}

// Evaluate small ballistic spray clusters only in tiles covered by live impacts.
// The same ray distance test clips drops against water, hulls and the shoreline.
uint WaterSprayMask(uint2 pixel)
{
    if (!(passOptions.w & HasSpray)) return 0u;
    uint2 tile = ScreenTile(pixel,uint2(16,16),renderSize);
    return sprayTiles[tile.y*4u+(tile.x>>2u)][tile.x & 3u];
}

float4 WaterSpray(uint2 pixel, float limit, uint mask, float3 ray)
{
    float opacity = 0.0, nearest = limit;
    uint budget = 4u;
    [loop] while (mask && budget)
    {
        uint j = firstbitlow(mask);
        mask &= mask-1u;
        float4 src = rippleSources[j];
        float3 origin = src.xyz-EyePosition();
        float along = dot(origin,ray);
        float3 offset = origin-ray*along;
        float extent = sprayRadius[j>>2u][j&3u];
        if (along < -extent || along > limit+extent || dot(offset,offset) > extent*extent) continue;
        --budget;
        float radius = SprayDropRadius(src.w);
        float invRadiusSq = rcp(radius*radius);
        [unroll] for (uint k = 0; k < 6u; ++k)
        {
            float4 drop = sprayDrops[j*6u+k];
            if (drop.w <= 0.0) continue;
            float3 dropPos = origin+drop.xyz;
            float depth = dot(dropPos,ray);
            if (depth <= 0.1 || depth >= limit) continue;
            float3 delta = dropPos-depth*ray;
            float r2 = dot(delta,delta)*invRadiusSq;
            if (r2 >= 1.0) continue;
            nearest = min(nearest,depth);
            opacity += (1.0-r2)*drop.w;
        }
    }
    if (opacity <= 0.0) return 0.0;
    float3 tint = max(0.0,ambientColor*ambientScale+sunColor*sunIntensity*saturate(sunDirection.z));
    tint *= float3(0.8,0.87,0.9);
    if (flags & FlagFog)
    {
        float4 air = FogAt(pixel,nearest);
        tint = tint*air.a+air.rgb;
    }
    return float4(tint,0.64*saturate(opacity));
}

static const uint ResolveEmpty = 0u;
static const uint ResolveRejected = 1u;
static const uint ResolveReady = 2u;

// An 8x8 output group covers 4x4 half-resolution cells plus a one-cell
// border. Keep full precision across lanes, including the history owner.
struct ResolveTap
{
    float3 relativePos;
    float3 normal;
    float4 delta;
    float4 material; // fallback base or protected emission, diffuse response
    float4 occlusion; // coloured local visibility loss, ambient visibility loss
    uint identity;
    uint glossy;
    uint state;
};

groupshared ResolveTap resolveTile[36];
groupshared uint resolveActivity;
// Low 16 bits select owners with nonzero corrections, high 16 select
// owners with a potentially bright outlier. Flashes bypass this mask.

ResolveTap LoadResolveTap(int2 cell)
{
    ResolveTap sampleData = (ResolveTap)0;
    if (any(cell < 0) || any(cell * 2 >= int2(renderSize))) return sampleData;
    int2 tap = int2(LightingPixel(uint2(cell)));
    if (!(rasterSurfaces[SurfaceIndex(uint2(tap))] & LightSurface)) return sampleData;
    // A real receiver may have a valid guide even if its FP16 delta
    // overflowed. Overwrite its history with zero on rejection.
    sampleData.state = ResolveRejected;
    bool ok;
    sampleData.relativePos = RelativeWorldAt(tap,ok);
    if (!ok) return sampleData;
    sampleData.delta = lightingDelta[cell];
    if (!all(isfinite(sampleData.delta))) return sampleData;
    sampleData.normal = FacingGBufferNormal(tap,sampleData.relativePos);
    if (passOptions.w & HasReceiverMaterials)
    {
        uint index = ReceiverIndex(uint2(cell));
        sampleData.identity = receiverMaterials[index];
        uint finish = receiverMaterials[index + ReceiverCells(renderSize.x,renderSize.y)];
        if (ReceiverHasEmission(sampleData.identity))
            sampleData.material = float4(UnpackCacheHdr10(finish),1.0);
        else
        {
            float3 base = 0.0;
            if (!(flags & FlagHasDiffuse)) base = ReceiverBase(finish);
            sampleData.material = float4(base,ReceiverDiffuse(finish));
        }
        sampleData.occlusion = UnpackRgba8(receiverMaterials[VisibilityIndex(uint2(cell),parity)]);
    }
    if (passOptions.w & SeparateGlossyGi)
        sampleData.glossy = giReservoirs[GlossyGiAddress(uint2(cell))];
    // Reuse the independent radiance channel so neither the outlier
    // rejection nor the signed history sees an already denoised bounce.
    [branch] if (passOptions.w & DenoiseDiffuseGi)
    {
        float3 yc = nrdDepth[cell] < 1000.0 ? nrdFiltered[cell].xyz : 0.0;
        float3 bounce = float3(yc.x-yc.z+yc.y,yc.x+yc.z,yc.x-yc.z-yc.y);
        if (all(isfinite(bounce)) && any(bounce > 0.0))
            sampleData.glossy = PackCacheHdr10(UnpackCacheHdr10(sampleData.glossy) + max(bounce,0.0));
    }
    [branch] if (passOptions.w & DenoiseSunShadow)
    {
        if (nrdDepth[cell] < 1000.0)
        {
            const float sunVis = saturate(nrdShadowOut[cell]);
            const float direct = RadiancePeak(sunColor) * sunIntensity * saturate(dot(sampleData.normal, sunDirection));
            const float maxSunShadow = direct > 0.0 ? 0.40 * direct / (direct + RadiancePeak(ambientColor) * ambientScale + 0.05) : 0.0;
            const float sigmaShadow = min(maxSunShadow * (1.0 - sunVis), 0.65);
            sampleData.delta.w = max(sampleData.delta.w * (1.0 - sunVis), sigmaShadow);
        }
    }
    sampleData.state = ResolveReady;
    return sampleData;
}

void StoreResolvedHistory(uint2 home, uint state, float4 centre)
{
    // ShadeLighting invalidates the guide on empty cells. Keep zero
    // stores on dark receivers so older light cannot reappear.
    if (state != ResolveEmpty)
        previousLighting[home] = centre;
}

// Only tiled resolve can skip the gather on an inactive footprint.
void StoreDarkHistory(uint2 home)
{
    const uint index = ResolveCentreIndex(home.x,home.y);
    StoreResolvedHistory(home,resolveTile[index].state,0.0);
}

float3 ResolveTint(int2 pixel, float3 source)
{
    if (flags & FlagHasDiffuse) return gbufferDiffuse[pixel].rgb;
    return saturate((max(source, 0.0) + 0.04) / (max(RadiancePeak(source), 0.0) + 0.16));
}

struct LightingCorrection
{
    float4 delta;
    float4 occlusion;
    float3 emission;
    float diffuse;
};

// Only a dispatched surface pass has populated the half-resolution
// receivers. A full-resolution flash can bypass this entire gather.
LightingCorrection GatherLighting(uint2 id, float3 relativePos, float3 n, float depth, float3 source,
    bool tiled, bool emitters, bool historyOwner, bool checkOutliers, inout float3 tint)
{
    const int2 pixel = int2(id);
    const uint2 home = id >> 1u;
    const bool materials = (passOptions.w & HasReceiverMaterials) != 0u;
    const float noiseFloor = ResolveNoiseFloor(emitters);
    const int centreIndex = int(ResolveCentreIndex(home.x,home.y));
    const int firstTap = centreIndex - 7;
    float4 materialSum = 0.0;
    float3 emissionSum = 0.0;
    float3 glossySum = 0.0;
    float4 occlusionSum = 0.0;
    float baseWeight = 0.0;
    // Only trust the centre's identity on the same plane. It belongs to
    // a rotating subpixel and can lie across a silhouette.
    // Fetch the centre once and reuse its plane test at tap four. Keep
    // the original summation order and tie breaking for bright samples.
    ResolveTap owner;
    [branch] if (tiled) owner = resolveTile[centreIndex];
    else owner = LoadResolveTap(int2(home));
    const float centrePlane = abs(dot(owner.relativePos-relativePos,n));
    const float centreAlignment = dot(owner.normal,n);
    const bool useIdentity = materials && owner.state == ResolveReady && centreAlignment > 0.97 &&
        centrePlane < max(0.01,depth*0.001);
    float4 sum = 0.0;
    float total = 0.0;
    float3 brightest = 0.0, second = 0.0;
    float4 centre = 0.0;
    float secondWeight = 0.0;
    float brightWeight = 0.0, positiveWeight = 0.0, energy = 0.0, energy2 = 0.0;
    // LightingPixel clamps each axis independently, including an unpaired
    // last pixel. Three diagonal coordinates cover all nine tap offsets.
    const float planeScale = ResolvePlaneScale(depth);
    float2 axisSquared[3];
    [unroll]
    for (int j = 0; j < 3; ++j)
    {
        const uint2 diagonal = uint2(max(int2(home) + (j - 1), 0));
        const float2 offset = float2(int2(LightingPixel(diagonal)) - pixel);
        axisSquared[j] = offset * offset;
    }
    [unroll]
    for (int i = 0; i < 9; ++i)
    {
        // When NRD already denoises diffuse GI, a 5-tap cross avoids 4 corner fetches/weights.
        if ((passOptions.w & DenoiseDiffuseGi) && (i & 1) == 0 && i != 4) continue;
        ResolveTap sampleData;
        if (i == 4) sampleData = owner;
        else
        {
            [branch] if (tiled) sampleData = resolveTile[firstTap + (i / 3) * 6 + i % 3];
            else sampleData = LoadResolveTap(int2(home) + int2(i % 3 - 1, i / 3 - 1));
        }
        if (sampleData.state != ResolveReady) continue;
        const float separation = i == 4 ? centrePlane : abs(dot(sampleData.relativePos - relativePos,n));
        const float similarity = saturate(i == 4 ? centreAlignment : dot(n,sampleData.normal));
        const float distanceSquared = axisSquared[i % 3].x + axisSquared[i / 3].y;
        float w = exp2(-0.2 * distanceSquared - separation * planeScale) * ResolveNormalWeight(similarity);
        if (materials)
        {
            if (useIdentity && !SameReceiverMaterial(owner.identity,sampleData.identity)) w *= 0.35;
            materialSum.w += sampleData.material.w * w;
            if (ReceiverHasEmission(sampleData.identity))
            {
                if (useIdentity && sampleData.identity == owner.identity)
                    emissionSum += min(sampleData.material.rgb,max(source.rgb,0.0)) * w;
            }
            else if (!(flags & FlagHasDiffuse) && any(sampleData.material.rgb > 0.0))
            {
                materialSum.rgb += sampleData.material.rgb * w;
                baseWeight += w;
            }
            occlusionSum += sampleData.occlusion * w;
        }
        const float4 sampleDelta = sampleData.delta;
        if (i == 4) centre = sampleDelta;
        sum += sampleDelta * w;
        [branch] if (sampleData.glossy) glossySum += UnpackCacheHdr10(sampleData.glossy)*w;
        total += w;
        if (checkOutliers && w > 0.01)
        {
            const float3 positive = max(sampleDelta.rgb, 0.0);
            const float peak = RadiancePeak(positive);
            energy += w * peak;
            energy2 += w * peak * peak;
            positiveWeight += w;
            if (peak > RadiancePeak(brightest))
            {
                second = brightest;
                secondWeight = brightWeight;
                brightest = positive;
                brightWeight = w;
            }
            else if (peak > RadiancePeak(second))
            {
                second = positive;
                secondWeight = w;
            }
        }
    }
    // At disocclusions there is no history. Two bright samples in the
    // same footprint can inflate each other's variance. Exclude both only
    // when the remaining taps still describe the receiving surface.
    float others = positiveWeight - brightWeight;
    if (checkOutliers && brightWeight > 0.0 && ResolveHasSupport(others, brightWeight, false, emitters))
    {
        const float peak = RadiancePeak(brightest);
        energy -= brightWeight * peak;
        energy2 -= brightWeight * peak * peak;
        const bool pair = secondWeight > 0.0 &&
            ResolveHasSupport(others - secondWeight, brightWeight + secondWeight, true, emitters);
        if (pair)
        {
            const float nextPeak = RadiancePeak(second);
            others -= secondWeight;
            energy -= secondWeight * nextPeak;
            energy2 -= secondWeight * nextPeak * nextPeak;
        }
        const float mean = max(0.0, energy / others);
        const float sigma = sqrt(max(0.0, energy2 / others - mean * mean));
        // Keep room for edges of real pools of light. A dark wall with
        // sparse emitter hits needs protection even when only partly visible.
        const float support = emitters ? smoothstep(0.05, 0.6, others) : smoothstep(0.6, 1.5, others);
        const float edgeFloor = emitters ? 0.03 : 0.12;
        const float floorLight = lerp(lerp(edgeFloor, noiseFloor, support), 0.12, smoothstep(0.0, 0.12, mean));
        const float limit = floorLight + 2.0 * mean + 3.0 * sigma;
        sum.rgb -= (brightest - LimitRadiance(brightest, limit)) * brightWeight;
        if (pair) sum.rgb -= (second - LimitRadiance(second, limit)) * secondWeight;
        // Keep the centre's own value, never the upsampled average. This
        // avoids feeding neighbours back into the next reprojection.
        const float centrePeak = RadiancePeak(centre.rgb);
        if (historyOwner && centrePeak > limit && centrePeak >= (pair ? RadiancePeak(second) : peak))
        {
            centre.rgb = min(centre.rgb, 0.0) + LimitRadiance(max(centre.rgb, 0.0), limit);
            // ShadeLighting has finished. Only this owner touches the
            // current short history, which becomes oldFastLighting next
            // frame. A rejected spike must not trigger its change detector.
            [branch] if (passOptions.y)
            {
                float4 recent = fastLighting[home];
                if (HasLightingSample(recent.w) && RadiancePeak(recent.rgb) > limit)
                {
                    recent.rgb = min(recent.rgb, 0.0) + LimitRadiance(max(recent.rgb, 0.0), limit);
                    fastLighting[home] = recent;
                }
            }
            // With NRD, a spike in the remaining corrections says nothing about the GI reservoir.
            if (!(passOptions.w & DenoiseDiffuseGi)) RejectGiOutlier(home, limit);
        }
    }
    // Surface shading has finished all reads of the old history.
    // Only the owner writes here, including on odd-sized targets.
    if (historyOwner) StoreResolvedHistory(home,owner.state,centre);
    // Thin trim can alternate between one marginal tap and no support
    // as the 2x2 lattice rotates. Fade weak support continuously.
    const float normalization = smoothstep(0.01,0.12,total) / max(total,0.05);
    if (!(flags & FlagHasDiffuse) && baseWeight > 0.0)
        tint = lerp(tint,materialSum.rgb/baseWeight,smoothstep(0.05,0.5,baseWeight));
    LightingCorrection result;
    // Keep view-dependent energy out of both diffuse history lengths.
    result.delta = (sum + float4(glossySum,0.0)) * normalization;
    result.occlusion = occlusionSum * normalization;
    result.emission = emissionSum * normalization;
    result.diffuse = materials && total > 0.0 ? saturate(materialSum.w/total) : 1.0;
    return result;
}

[numthreads(8, 8, 1)]
void ResolveLighting(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex)
{
    // A configured effect can have no work this frame. Keep flash-only
    // pixels on the full-resolution path even without a local shadow pass.
    const bool surface = (passOptions.w & HasSurfaceDispatch) != 0u;
    const bool gi = FiltersLightingOutliers(flags,areaCount);
    const bool emitters = EmissiveReceiver((flags & FlagEmissive) != 0u, (flags & FlagHasEmissive) != 0u, areaCount);
    const float noiseFloor = ResolveNoiseFloor(emitters);
    const bool tiled = surface;
    // Only uniform constants control the barrier. Edge and water lanes
    // must finish their loads before taking any per-pixel exit.
    if (tiled)
    {
        if (lane == 0u) resolveActivity = 0u;
        uint activity = 0u;
        if (lane < 36u)
        {
            int2 origin = int2(id.xy >> 3u) * 4 - 1;
            ResolveTap tap = LoadResolveTap(origin + int2(lane % 6u,lane / 6u));
            resolveTile[lane] = tap;
            if (tap.state == ResolveReady && (tap.glossy || any(tap.delta != 0.0) || any(tap.occlusion != 0.0)))
            {
                const uint owners = ResolveOwners(lane % 6u,lane / 6u);
                activity = owners;
                // Allow for rounding at the minimum limit, including in the halo.
                if (gi && RadiancePeak(tap.delta.rgb) >= noiseFloor - 0.001) activity |= owners << 16u;
            }
        }
        uint combined = WaveActiveBitOr(activity);
        GroupMemoryBarrierWithGroupSync();
        if (WaveIsFirstLane() && combined) InterlockedOr(resolveActivity,combined);
        GroupMemoryBarrierWithGroupSync();
    }
    if (any(id.xy >= renderSize)) return;
    const int2 pixel = int2(id.xy);
    const float4 source = sceneColor[pixel];
    const uint sprayMask = WaterSprayMask(id.xy);
    if (waterFlags)
    {
        const float4 guide = waterGuide[pixel];
        if (guide.z > 0.0 && all(isfinite(guide)))
        {
            const float3 litWater = max(0.0, source.rgb + ResolveWater(id.xy,guide));
            float4 air = float4(0,0,0,1);
            float4 spray = 0.0;
            if ((flags & FlagFog) || sprayMask)
            {
                const float3 waterPos = WaterRelative(id.xy,guide.z);
                const float reach = length(waterPos);
                if (flags & FlagFog) air = FogAt(id.xy,reach);
                if (sprayMask && reach > 0.0) spray = WaterSpray(id.xy,reach,sprayMask,waterPos/reach);
            }
            litComposite[id.xy] = float4(lerp(litWater * air.a + air.rgb,spray.rgb,spray.a), source.a);
            return;
        }
    }
    const uint2 home = id.xy / 2u;
    const bool historyOwner = surface && gi && (flags & FlagLightingHistory) && all(id.xy == LightingPixel(home));
    const uint activity = tiled ? ResolveOwnerActivity(resolveActivity,home.x,home.y) : (surface ? 0xffffffffu : 0u);
    const bool mirrorTile = MirrorTile(id.xy);
    const bool optics = mirrorTile || (passOptions.w & HasMedia);
    // The full-resolution water and spray path above still covers the
    // horizon. Hull caustics require at least one traced water cell.
    bool mayBounce = waterBounce.w > 0.0;
    [branch] if (mayBounce && (waterHistory & WaterTileDispatch))
        mayBounce = workList[WaterTileCountIndex] != 0u;
    // Empty neighbourhoods need no depth or world reconstruction unless
    // an independent full-resolution effect can still modify this pixel.
    [branch] if (!activity && !optics && !(flags & FlagFog) && !sprayMask &&
        !mayBounce && !HasFlashShadows())
    {
        if (historyOwner && tiled) StoreDarkHistory(home);
        litComposite[id.xy] = source;
        return;
    }
    bool valid;
    const float3 relativePos = RelativeWorldAt(pixel, valid);
    const float depth = dot(worldToClip[3].xyz, relativePos);
    float reach = valid ? length(relativePos) : 96.0;
    float3 front = source.rgb;
    bool optical = false;
    float4 spray = 0.0;
    [branch] if (optics || sprayMask)
    {
        // Optics and spray share the primary ray. Only sky pixels or
        // degenerate depths need a separate unprojection.
        float opticalReach = valid ? reach : farClip;
        const bool surfaceRay = valid && depth > 0.01;
        const bool opticalCandidate = surfaceRay || (!valid && (passOptions.w & HasMedia));
        float3 direction = 0.0;
        bool rayValid = surfaceRay;
        if (surfaceRay) direction = relativePos/max(0.01,reach);
        else if (opticalCandidate || sprayMask)
        {
            float3 ray = ViewRay(UnjitteredUV(float2(pixel)+0.5),rayValid);
            if (rayValid) direction = normalize(ray);
        }
        if (optics && opticalCandidate && rayValid)
        {
            float3 mirrorLight;
            optical = OpticalPrimary(id.xy,mirrorTile,direction,opticalReach,mirrorLight);
            if (optical)
            {
                RayDesc camera;
                camera.Origin = EyePosition();
                camera.Direction = direction;
                camera.TMin = nearClip;
                camera.TMax = opticalReach;
                front = mirrorLight * PaneTransmission(camera,camera.TMax,PaneMask);
                reach = opticalReach;
                // This owner bypasses the GI history store. Never validate
                // stale radiance against the newly shaded opaque surface.
                if (historyOwner) lightingSurface[home] = 0.0;
            }
        }
        if (sprayMask && rayValid)
            spray = WaterSpray(id.xy,(valid || optical) ? reach : 50.0,sprayMask,direction);
    }
    float4 fog = float4(0,0,0,1);
    if (flags & FlagFog) fog = FogAt(id.xy,reach);
    const float rise = relativePos.z + waterBounce.z;
    const bool nearWater = mayBounce && reach < 24.0 && rise > 0.025 && rise < 2.4;
    if (optical || !valid || (!surface && !nearWater && !HasFlashShadows()) || depth <= 0.01 || depth > 100.0)
    {
        litComposite[id.xy] = float4(lerp(front * fog.a + fog.rgb,spray.rgb,spray.a), source.a);
        return;
    }
    uint flashCell;
    const uint flashes = FlashWordMask(relativePos,reach,flashCell);
    // A thin receiver can miss every half-resolution tap and still receive a flash shadow.
    const bool shade = activity || flashes;
    if (!shade && historyOwner && tiled) StoreDarkHistory(home);

    // Use this frame's waves outside the opaque history, including when
    // caustics are the only effect. Share the receiver normal and tint.
    float3 n = 0.0;
    if (shade || nearWater) n = FacingGBufferNormal(pixel,relativePos);
    float3 bounce = 0.0;
    [branch] if (nearWater) bounce = ReflectedWaterLight(relativePos,n,rise,reach);
    if (!shade)
    {
        if (any(bounce > 0.0)) front += ResolveTint(pixel,source.rgb) * bounce;
        litComposite[id.xy] = float4(lerp(front * fog.a + fog.rgb,spray.rgb,spray.a), source.a);
        return;
    }
    // Keep the bounce independent of the rotating half-resolution support.
    float3 tint = ResolveTint(pixel,source.rgb);
    front += tint * bounce;
    LightingCorrection lighting = (LightingCorrection)0;
    lighting.diffuse = 1.0;
    [branch] if (surface)
        lighting = GatherLighting(id.xy,relativePos,n,depth,source.rgb,tiled,emitters,
            historyOwner,!(passOptions.w & DenoiseDiffuseGi) && gi && (activity >> 16u),tint);
    const float4 correction = lighting.delta;
    const float4 occlusion = lighting.occlusion;
    const float diffuse = lighting.diffuse;
    const bool materials = (passOptions.w & HasReceiverMaterials) != 0u;
    // Bound the shadow correction by the direct-light headroom above ambient
    // light, emission and any DXR reflection already composited into sceneColor
    // (both opaque SSR/DXR reflections and forward storefront glass panes).
    float3 reflectionFloor = 0.0;
    if (flags & FlagReflections)
    {
        const float4 rtRefl = outputReflection[id.xy];
        if (rtRefl.a > 0.0 && all(isfinite(rtRefl.rgb)))
        {
            const float4 spec = gbufferSpecular[pixel];
            float gloss = spec.g;
            const float bound = FinishGlossBound(gloss, spec.r, verticalFinish.x, verticalFinish.y, verticalFinish.z, verticalFinish.w);
            if (bound > gloss && VerticalFinishApplies(n.z, materialId[pixel])) gloss = bound;
            const float ndv = saturate(dot(n, -relativePos / max(reach, 0.01)));
            reflectionFloor = max(0.0, rtRefl.rgb) * ReflectionShadowFloorWeight(max(spec.r, spec.b), gloss, ndv);
        }
        const uint2 glassSize = max(renderSize >> 1u, uint2(1u, 1u));
        const float4 glassRefl = outputGlassReflection[min(id.xy >> 1u, glassSize - 1u)];
        if (glassRefl.a > 0.0 && glassRefl.a < depth + 0.05 && all(isfinite(glassRefl.rgb)))
            reflectionFloor += max(0.0, glassRefl.rgb);
    }
    float3 shadowable = max(0.0, source.rgb - reflectionFloor);
    float3 ambientLoss = 0.0;
    if (materials)
    {
        float3 reflected = max(0.0, source.rgb - lighting.emission - reflectionFloor);
        float3 ambient = min(reflected,max(0.0,tint * ambientColor * (ambientScale*0.85*diffuse)));
        shadowable = reflected - ambient;
        float ao = occlusion.a;
        if (!(flags & FlagScreenAO) && !(qualityFlags & DisableContactGI))
            ao = AmbientBounceLoss(ao,saturate(dot(tint,float3(0.2126,0.7152,0.0722))));
        const float directLuma = dot(max(shadowable, 0.0), float3(0.2126, 0.7152, 0.0722));
        ao *= 1.0 - 0.65 * smoothstep(0.35, 1.2, directLuma);
        ambientLoss = ambient * ao;
    }
    else if ((flags & FlagHasDiffuse) && (flags & (FlagSunShadows | FlagLocalShadows)))
        shadowable = max(0.0, shadowable - tint * ambientColor * ambientScale * 0.85);
    float3 flashShadow = 0.0;
    if (flashes)
        flashShadow = FlashShadow(relativePos, reach, n, tint, source.rgb, max(0.0, shadowable), flashes, flashCell);
    // Signed storefront corrections share the bilateral lighting resolve. Never
    // remove ambient light or energy already taken by flash and generic shadows.
    const float3 shadow = saturate(correction.w + occlusion.rgb);
    const float3 remaining = max(0.0, shadowable - flashShadow) * (1.0 - shadow);
    const float3 transfer = min(correction.rgb,0.0) + max(correction.rgb,0.0) * diffuse;
    const float3 adjustment = max(tint * transfer, -0.9 * remaining);
    const float3 lit = front - ambientLoss - flashShadow - (shadowable - flashShadow) * shadow + adjustment;
    litComposite[id.xy] = float4(lerp(lit * fog.a + fog.rgb,spray.rgb,spray.a), source.a);
}
