bool HasFlashShadows()
{
    return flashWords != 0u && (flags & FlagLocalShadows) != 0u;
}

uint FlashWordMask(float3 relativePos, float distanceToEye, out uint cellBase)
{
    cellBase = ~0u;
    if (!HasFlashShadows() || distanceToEye >= LightingRange(budgetPressure)) return 0u;
    const LightIterator grid = BeginLights(EyePosition() + relativePos);
    if (!grid.inGrid) return flashWords;
    cellBase = grid.cellBase;
    if (disabledOptimizations & DisableSparseLights) return flashWords;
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
    const float3 origin = LightingOrigin(relativePos,n,distanceToEye);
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
    uint2 tile = pixel*16u/renderSize;
    return sprayTiles[tile.y*4u+(tile.x>>2u)][tile.x & 3u];
}

float4 WaterSpray(uint2 pixel, float limit, uint mask)
{
    if (!mask) return 0.0;
    bool ok;
    float3 ray = ViewRay(UnjitteredUV(float2(pixel)+0.5),ok);
    if (!ok) return 0.0;
    ray = normalize(ray);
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
        if (along < -3.0 || along > limit+3.0 || dot(offset,offset) > 9.0) continue;
        --budget;
        uint packed = sprayMotion[j>>2u][j&3u];
        uint seed = Hash((packed>>16u) ^ asuint(src.x) ^ Hash(asuint(src.y)));
        float heading = float(packed & 32767u)/5215.0-3.141593;
        float power = saturate(ripplePower[j>>2u][j&3u]*10.0);
        float t = src.w;
        [unroll] for (uint k = 0; k < 6u; ++k)
        {
            float angle = Random(seed)*6.2831853;
            if (packed & 32768u) angle = heading + ((k&1u) ? 1.0 : -1.0)*(1.3+angle*0.18);
            float speed = 1.2+Random(seed)*1.8;
            float height = (2.1+Random(seed)*2.1)*t*power-4.905*t*t;
            if (height <= 0.0) continue;
            float2 lateral = float2(cos(angle),sin(angle))*speed + waterWind.xy*0.25*saturate(waterWind.z);
            float3 dropPos = origin+float3(lateral*t,height);
            float depth = dot(dropPos,ray);
            if (depth <= 0.1 || depth >= limit) continue;
            float radius = 0.026 + 0.075*t;
            float3 delta = dropPos-depth*ray;
            float r2 = dot(delta,delta)/(radius*radius);
            if (r2 >= 1.0) continue;
            nearest = min(nearest,depth);
            opacity += (1.0-r2)*power *
                smoothstep(0.0,0.12,height)*(1.0-smoothstep(0.45,0.8,t));
        }
    }
    float3 tint = max(0.0,ambientColor*ambientScale+sunColor*sunIntensity*saturate(sunDirection.z));
    tint *= float3(0.8,0.87,0.9);
    if (opacity > 0.0 && (flags & FlagFog))
    {
        float4 air = FogAt(pixel,nearest);
        tint = tint*air.a+air.rgb;
    }
    return float4(tint,0.64*saturate(opacity));
}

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
    uint valid;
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
            sampleData.material = float4(UnpackCacheHdr(ReceiverBase(finish >> 16u)),1.0);
        else
        {
            float3 base = 0.0;
            if (!(flags & FlagHasDiffuse)) base = ReceiverBase(finish);
            sampleData.material = float4(base,ReceiverDiffuse(finish));
        }
        sampleData.occlusion = UnpackRgba8(receiverMaterials[VisibilityIndex(uint2(cell),parity)]);
    }
    sampleData.valid = 1u;
    return sampleData;
}

float3 ResolveTint(int2 pixel, float3 source)
{
    if (flags & FlagHasDiffuse) return gbufferDiffuse[pixel].rgb;
    return saturate((max(source, 0.0) + 0.04) / (max(RadiancePeak(source), 0.0) + 0.16));
}

[numthreads(8, 8, 1)]
void ResolveLighting(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex)
{
    const bool surface = (flags & (FlagProbes | FlagSunShadows | FlagLocalShadows |
        FlagAmbientOcclusion | FlagDiffuseGI | FlagEmissive)) != 0u;
    const bool emitters = EmissiveReceiver((flags & FlagEmissive) != 0u, (flags & FlagHasEmissive) != 0u, areaCount);
    const float noiseFloor = ResolveNoiseFloor(emitters);
    const bool tiled = surface && !(disabledOptimizations & DisableResolveTile);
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
            if (tap.valid && (any(tap.delta != 0.0) || any(tap.occlusion != 0.0)))
            {
                const uint owners = ResolveOwners(lane % 6u,lane / 6u);
                activity = owners;
                // Allow for rounding at the minimum limit, including in the halo.
                if (RadiancePeak(tap.delta.rgb) >= noiseFloor - 0.001) activity |= owners << 16u;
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
            float reach = 0.0;
            if ((flags & FlagFog) || sprayMask) reach = length(WaterRelative(id.xy,guide.z));
            if (flags & FlagFog) air = FogAt(id.xy,reach);
            float4 spray = WaterSpray(id.xy,reach,sprayMask);
            litComposite[id.xy] = float4(lerp(litWater * air.a + air.rgb,spray.rgb,spray.a), source.a);
            return;
        }
    }
    const bool gi = (flags & (FlagDiffuseGI | FlagEmissive)) != 0u;
    const uint2 home = id.xy / 2u;
    const bool historyOwner = gi && (flags & FlagLightingHistory) && all(id.xy == LightingPixel(home));
    const uint activity = tiled ? ResolveOwnerActivity(resolveActivity,home.x,home.y) : (surface ? 0xffffffffu : 0u);
    const bool mirrorTile = MirrorTile(id.xy);
    const bool optics = mirrorTile || (passOptions.w & HasMedia);
    // Empty neighbourhoods need no depth or world reconstruction unless
    // an independent full-resolution effect can still modify this pixel.
    [branch] if (!activity && !optics && !(flags & FlagFog) && !sprayMask &&
        !(waterBounce.w > 0.0) && !HasFlashShadows())
    {
        if (historyOwner) previousLighting[home] = 0.0;
        litComposite[id.xy] = source;
        return;
    }
    bool valid;
    const float3 relativePos = RelativeWorldAt(pixel, valid);
    const float depth = dot(worldToClip[3].xyz, relativePos);
    float reach = valid ? length(relativePos) : 96.0;
    float3 front = source.rgb;
    bool optical = false;
    [branch] if (optics)
    {
        float opticalReach = valid ? reach : farClip;
        float3 opticalDir = relativePos/max(0.01,opticalReach);
        bool opticalValid = valid && depth > 0.01;
        if (!valid && (passOptions.w & HasMedia))
        {
            float3 ray = ViewRay(UnjitteredUV(float2(pixel)+0.5),opticalValid);
            if (opticalValid) opticalDir = normalize(ray);
        }
        if (opticalValid)
        {
            float3 mirrorLight;
            optical = OpticalPrimary(id.xy,mirrorTile,opticalDir,opticalReach,mirrorLight);
            if (optical)
            {
                RayDesc camera;
                camera.Origin = EyePosition();
                camera.Direction = opticalDir;
                camera.TMin = nearClip;
                camera.TMax = opticalReach;
                front = mirrorLight * PaneTransmission(camera,camera.TMax,PaneMask);
                reach = opticalReach;
                // This owner bypasses the GI history store. Never validate
                // stale radiance against the newly shaded opaque surface.
                if (historyOwner) lightingSurface[home] = 0.0;
            }
        }
    }
    float4 fog = float4(0,0,0,1);
    if (flags & FlagFog) fog = FogAt(id.xy,reach);
    float4 spray = WaterSpray(id.xy,(valid || optical) ? reach : 50.0,sprayMask);
    const float rise = relativePos.z + waterBounce.z;
    const bool nearWater = waterBounce.w > 0.0 && reach < 24.0 && rise > 0.025 && rise < 2.4;
    if (optical || !valid || (!surface && !nearWater) || depth <= 0.01 || depth > 100.0)
    {
        litComposite[id.xy] = float4(lerp(front * fog.a + fog.rgb,spray.rgb,spray.a), source.a);
        return;
    }
    uint flashCell;
    const uint flashes = FlashWordMask(relativePos,reach,flashCell);
    // Flashes use full-resolution receivers even on empty half-res tiles.
    const bool shade = surface && (activity || flashes);
    if (!shade && historyOwner) previousLighting[home] = 0.0;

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
    const bool checkOutliers = gi && (activity >> 16u);
    const int2 localCell = int2((id.xy & 7u) >> 1u);
    const int firstTap = localCell.y * 6 + localCell.x;
    const bool materials = (passOptions.w & HasReceiverMaterials) != 0u;
    float4 materialSum = 0.0;
    float3 emissionSum = 0.0;
    float4 occlusionSum = 0.0;
    float baseWeight = 0.0;
    // Only trust the centre's identity on the same plane. It belongs to
    // a rotating subpixel and can lie across a silhouette.
    // Fetch the centre once and reuse its plane test at tap four. Keep
    // the original summation order and tie breaking for bright samples.
    ResolveTap owner;
    [branch] if (tiled) owner = resolveTile[firstTap + 7];
    else owner = LoadResolveTap(int2(home));
    const float centrePlane = abs(dot(owner.relativePos-relativePos,n));
    const float centreAlignment = dot(owner.normal,n);
    const bool useIdentity = materials && owner.valid && centreAlignment > 0.97 &&
        centrePlane < max(0.01,depth*0.001);
    float4 sum = 0.0;
    float total = 0.0;
    float3 brightest = 0.0, second = 0.0;
    float4 centre = 0.0;
    float secondWeight = 0.0;
    float brightWeight = 0.0, positiveWeight = 0.0, energy = 0.0, energy2 = 0.0;
    [unroll]
    for (int i = 0; i < 9; ++i)
    {
        const int2 cell = pixel / 2 + int2(i % 3 - 1, i / 3 - 1);
        ResolveTap sampleData;
        if (i == 4) sampleData = owner;
        else
        {
            [branch] if (tiled) sampleData = resolveTile[firstTap + (i / 3) * 6 + i % 3];
            else sampleData = LoadResolveTap(cell);
        }
        if (!sampleData.valid) continue;
        const int2 tap = int2(LightingPixel(uint2(cell)));
        const float separation = i == 4 ? centrePlane : abs(dot(sampleData.relativePos - relativePos,n));
        const float planeError = separation / max(0.05,depth * 0.005);
        const float similarity = saturate(i == 4 ? centreAlignment : dot(n,sampleData.normal));
        const float2 offset = float2(tap - pixel);
        float w = exp2(-0.2 * dot(offset, offset) - 2.0 * planeError) * pow(similarity, 16.0);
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
                if (recent.w >= 0.0 && RadiancePeak(recent.rgb) > limit)
                {
                    recent.rgb = min(recent.rgb, 0.0) + LimitRadiance(max(recent.rgb, 0.0), limit);
                    fastLighting[home] = recent;
                }
            }
            RejectGiOutlier(home, limit);
        }
    }
    // Surface shading has finished all reads of the old history. Exactly
    // one lane per cell writes here, including on odd-sized targets.
    // Early exits for missing receivers have an invalid lightingSurface.
    if (historyOwner) previousLighting[home] = centre;
    // A thin receiver can miss every half-resolution tap and still cast or receive a flash shadow.
    // Thin trim can alternate between one marginal tap and no support
    // as the 2x2 lattice rotates. Fade weak support continuously.
    const float normalization = smoothstep(0.01,0.12,total) / max(total,0.05);
    const float4 correction = sum * normalization;
    const float4 occlusion = occlusionSum * normalization;
    // Fall back to the HDR chromaticity on builds without a compatible diffuse buffer.
    float3 tint = ResolveTint(pixel,source.rgb);
    // Keep the bounce independent of the rotating half-resolution support.
    front += tint * bounce;
    if (!(flags & FlagHasDiffuse) && baseWeight > 0.0)
        tint = lerp(tint,materialSum.rgb/baseWeight,smoothstep(0.05,0.5,baseWeight));
    float diffuse = materials && total > 0.0 ? saturate(materialSum.w/total) : 1.0;
    // Bound the shadow correction by the direct-light headroom above the ambient estimate.
    float3 shadowable = source.rgb;
    float3 ambientLoss = 0.0;
    if (materials)
    {
        float3 reflected = max(0.0,source.rgb - emissionSum*normalization);
        float3 ambient = min(reflected,max(0.0,tint * ambientColor * (ambientScale*0.85*diffuse)));
        shadowable = reflected - ambient;
        float ao = occlusion.a;
        if (!(flags & FlagScreenAO) && !(qualityFlags & DisableContactGI))
            ao = AmbientBounceLoss(ao,saturate(dot(tint,float3(0.2126,0.7152,0.0722))));
        ambientLoss = ambient * ao;
    }
    else if ((flags & FlagHasDiffuse) && (flags & (FlagSunShadows | FlagLocalShadows)))
        shadowable = max(0.0, source.rgb - tint * ambientColor * ambientScale * 0.85);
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
