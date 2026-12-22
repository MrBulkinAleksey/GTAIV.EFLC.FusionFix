// Half-resolution incident diffuse radiance and fractional occlusion of the already shaded HDR input.
// RGB is signed incident light before receiver albedo. Alpha is the
// temporal mean squared innovation, or a marker for missing or initial colour.
RWTexture2D<float4> fastLighting : register(u28);
RWTexture2D<float4> oldFastLighting : register(u29);
RWTexture2D<float4> lightingDelta : register(u9);
RWTexture2D<float4> litComposite : register(u10);
RWTexture2D<float4> previousLighting : register(u13);
RWTexture2D<float4> lightingSurface : register(u14);
RWTexture2D<float4> previousSurface : register(u15);

float3 SurfaceWaveNormal(float2 xy, float3 pos, out float2 nearWake, out float2 ripple);

#include "dxrlightinggrid.hlsli"

uint LightingMaterialClass(uint2 pixel)
{
    if (!(passOptions.w & HasMaterialGuide)) return 0u;
    return uint(materialId[pixel] * 255.0 + 0.5) & 7u;
}

float LightingGuideLuma(float tagged)
{
    return asfloat(LightingLumaBits(asuint(tagged)));
}

float2 LightingGrid(float2 projected, uint phase)
{
    return float2(LightingCoordinate(projected.x,renderSize.x,phase & 1u),
                  LightingCoordinate(projected.y,renderSize.y,(phase >> 1u) & 1u));
}

// Only offset neighbours need bounds checks. LightingCoordinate already
// clamps the nearest cell, including the short last step on odd grids.
bool InsideLightingGrid(int2 cell)
{
    return all(uint2(cell) < ((renderSize + 1u) >> 1u));
}

bool PreviousCell(float2 projected, out int2 cell)
{
    cell = 0;
    if (!InsidePreviousRaster(projected)) return false;
    cell = int2(LightingGrid(projected,frame - 1u) + 0.5);
    return true;
}

// Both lighting passes use the previous frame's rotating half-resolution grid.
bool ProjectLightingReceiver(uint2 pixel, float3 relative, out float2 grid, out float depth, out float speed)
{
    grid = 0.0;
    depth = speed = 0.0;
    const float4 prev = mul(relativeWorldToPreviousClip,float4(relative,1.0));
    if (!(prev.w > 0.01)) return false;
    const ReceiverHistory history = ProjectReceiverHistory(pixel,PreviousRaster(prev),prev.w,
        dot(worldToClip[3].xyz,relative));
    if (!InsidePreviousRaster(history.pixel)) return false;
    depth = history.depth;
    speed = ReceiverHistorySpeed(pixel,history.pixel,history.driftSquared);
    grid = LightingGrid(history.pixel,frame - 1u);
    return true;
}

bool SameBuildingShadow(int2 tap, float depth, float3 n, uint category)
{
    const float4 guide = previousSurface[tap];
    return guide.w < 0.0 && isfinite(guide.w) && abs(guide.z-depth) < depth*0.002 &&
        dot(UnpackOctNormal(guide.xy),n) > 0.99 && LightingHistoryClass(asuint(guide.w)) == category;
}

// Clear receivers and dynamic casters never seed the building bit. Near
// receivers keep the full contact test. At distance require the whole
// reprojection footprint to agree before extending a stationary shadow.
bool ReuseBuildingShadow(uint2 pixel, float3 relativePos, float3 n, out bool extend)
{
    extend = false;
    const uint phase = SunShadowPhase(frame,pixel.x >> 1u,pixel.y >> 1u);
    if (!phase || !(flags & 0x80000000u) || !(passOptions.w & HasSurfaceHistory) ||
        (passOptions.w & HasLodTransitions) || (qualityFlags & DisableLightingReuse)) return false;
    const float4 prev = mul(relativeWorldToPreviousClip,float4(relativePos,1.0));
    if (!(prev.w >= 18.0 && dot(relativePos,relativePos) >= 18.0*18.0)) return false;
    const float2 projected = PreviousRaster(prev);
    const float2 motion = HistoryMotion(projected,pixel);
    const float motionSq = dot(motion,motion);
    if (!(motionSq <= 4.0) || !InsidePreviousRaster(projected) || !FollowsCamera(pixel,motion)) return false;
    const uint category = LightingMaterialClass(pixel);
    if (category == 2u) return false;
    const float2 grid = LightingGrid(projected,frame-1u);
    const int2 nearest = int2(grid+0.5);
    if (!SameBuildingShadow(nearest,prev.w,n,category)) return false;
    const bool farReuse = (passOptions.w & HasMaterialGuide) && FarShadowReuse(prev.w,motionSq,category);
    if (!farReuse) return (phase & 1u) != 0u;
    const int2 corner = int2(floor(grid));
    if (!InsideLightingGrid(corner) || !InsideLightingGrid(corner+1)) return false;
    [unroll] for (int j=0; j<4; ++j)
    {
        const int2 tap = corner + int2(j&1,j>>1);
        [branch] if (any(tap != nearest))
            if (!SameBuildingShadow(tap,prev.w,n,category)) return false;
    }
    extend = phase != 3u;
    return true;
}

float4 FilterReceiverOcclusion(float4 fresh, float4 prior, float keep)
{
    // A lamp can move over stationary asphalt while luma stays constant.
    // Respond to changes in any channel independently of the GI history.
    float change = smoothstep(0.035,0.22,RadiancePeak(abs(fresh.rgb-prior.rgb)));
    float4 filtered = fresh;
    filtered.rgb = lerp(fresh.rgb,prior.rgb,min(keep,0.75)*(1.0-0.8*change));
    if (!(changedCoverage & FlagScreenAO))
        filtered.a = lerp(fresh.a,prior.a,keep);
    // Avoid holding the final few UNORM steps on a fully lit tile.
    return max(0.0,filtered - step(fresh,0.0)*(0.5/255.0));
}

// The reservoir and both history lengths share the nearest depth and
// normal test. Keep their distinct normal thresholds and edge policies.
struct LightingProjection
{
    float2 grid;
    int2 cell;
    float depth, speed, reactive;
    float2 nearest; // normal agreement and unsigned luminance
    uint category;
};

static const float InvalidAlignment = -2.0;

// New screen-space coverage changes the residual being estimated.
// Restart both accumulation and adaptive sampling from the current frame.
bool HasShortLightingHistory()
{
    return passOptions.y == ReuseShortLighting && !(changedCoverage & FlagScreenGI);
}

float LightingStability(float previous, float current)
{
    float difference = abs(previous-current) / max(0.04,max(previous,current));
    return 1.0 - smoothstep(0.12,0.55,difference);
}

float2 MatchLightingSurface(int2 cell, float depth, float3 n, uint category)
{
    float4 guide = previousSurface[cell];
    if (!all(isfinite(guide)) || LightingHistoryClass(asuint(guide.w)) != category ||
        !(guide.z > 0.0 && abs(guide.z-depth) <= max(0.06,0.012*depth)))
        return float2(InvalidAlignment,0.0);
    return float2(dot(UnpackOctNormal(guide.xy),n),LightingGuideLuma(guide.w));
}

LightingProjection ProjectLighting(uint2 pixel, float3 relative, float3 n, bool resample)
{
    LightingProjection prior = (LightingProjection)0;
    // A cut still seeds the next frame. One read feeds every history tap.
    if (flags & FlagLightingHistory) prior.category = LightingMaterialClass(pixel);
    const bool accumulate = (passOptions.w & HasSurfaceHistory) != 0u;
    // Seeding a GI reservoir still needs the mask on a cut. Screen hits,
    // misses and direct-only samples have no other consumer for it.
    [branch] if (!accumulate && !resample) return prior;
    prior.reactive = ReceiverReactivity(pixel);
    if (prior.reactive >= 1.0) return prior;
    if (!accumulate) return prior;
    if (!ProjectLightingReceiver(pixel,relative,prior.grid,prior.depth,prior.speed)) return prior;
    prior.cell = int2(prior.grid + 0.5);
    prior.nearest = MatchLightingSurface(prior.cell,prior.depth,n,prior.category);
    return prior;
}

float4 AccumulateLighting(uint2 cell, uint2 pixel, float3 relativePos, float3 n, float4 sampleValue, bool building,
    LightingProjection reprojection, inout float4 occlusion, out float4 fastSample)
{
    const float depth = dot(worldToClip[3].xyz, relativePos);
    const float luma = dot(max(sceneColor[pixel].rgb, 0.0), float3(0.2126, 0.7152, 0.0722));
    const float tagged = asfloat(LightingHistoryWord(asuint(luma),reprojection.category));
    lightingSurface[cell] = float4(PackOctNormal(n), depth, building ? -tagged : tagged);
    fastSample = float4(clamp(sampleValue.rgb, -64.0, 64.0), InitialLightingSample);
    if (!reprojection.depth) return sampleValue;
    const int2 tap = reprojection.cell;
    const float velocity = reprojection.speed;
    const float trust = 1.0 - reprojection.reactive;
    const float2 nearest = reprojection.nearest;
    const float stable = LightingStability(nearest.y,luma);
    const bool reuseTaps = !(disabledOptimizations & DisableLightingTaps);
    const float shadowPersistence = lerp(0.84, 0.46, saturate(velocity / 16.0));
    float4 history = 0.0;
    float4 result = sampleValue;
    const bool separate = (passOptions.w & HasReceiverMaterials) != 0u;
    const float shadowLimit = !separate && (changedCoverage & FlagScreenAO) ? 0.35 : 1.0;
    const float4 fresh = occlusion;
    float4 lastOcclusion = 0.0;
    // The nearest fallback accepts a wider normal cone than GI. If it
    // has zero weight, the same tap also contributes nothing below.
    const float nearestAlignment = smoothstep(0.82,0.97,nearest.x);
    // Empty cells invalidate the surface without clearing their payload.
    // The comparison path must also respect this validity check.
    const bool useNearest = nearest.x > InvalidAlignment && (!reuseTaps || (nearestAlignment > 0.0 && stable > 0.0));
    [branch] if (useNearest)
    {
        history = previousLighting[tap];
        if (separate) lastOcclusion = UnpackRgba8(receiverMaterials[VisibilityIndex(uint2(tap),parity ^ 1u)]);
    }
    if (useNearest && all(isfinite(history)))
    {
        const float keep = nearestAlignment * trust * stable * shadowPersistence;
        // Visibility can change even on a stationary, uniformly lit receiver.
        const float edge = smoothstep(0.12, 0.45, abs(sampleValue.w - history.w));
        if (isfinite(keep))
        {
            result.w = lerp(sampleValue.w,history.w,min(keep,shadowLimit)*ShadowHistoryWeight(velocity,edge));
            if (separate) occlusion = FilterReceiverOcclusion(fresh,lastOcclusion,keep);
        }
    }
    if (!UsesIndirectLighting(flags,areaCount)) return result;

    // Measure both axes from the nearest tap already used for shadows.
    // Flipping an axis selects its other neighbour and its distance weight.
    const float2 deltaCell = reprojection.grid - float2(tap);
    const float2 otherWeight = abs(deltaCell);
    const float2 nearWeight = 1.0 - otherWeight;
    float secondMoment = 0.0;
    float4 sum = 0.0;
    float4 priorOcclusion = 0.0;
    float4 shortSum = 0.0;
    float shortWeight = 0.0;
    float3 positiveSum = 0.0;
    float weight = 0.0;
    const bool useShort = HasShortLightingHistory();
    [unroll]
    for (int i = 0; i < 4; ++i)
    {
        const int2 at = tap + int2(LightingHistoryOffset(i & 1,deltaCell.x),
                                   LightingHistoryOffset(i & 2,deltaCell.y));
        const float footprint = ((i & 1) ? otherWeight.x : nearWeight.x) *
                                ((i & 2) ? otherWeight.y : nearWeight.y);
        // LightingCoordinate clamps to [0,last]. Only the zero-weight
        // neighbour above the last cell can be out of bounds.
        if (i != 0 && (reuseTaps ? footprint == 0.0 : any(at * 2 >= int2(renderSize)))) continue;
        const bool sameTap = reuseTaps && i == 0;
        float alignment = nearest.x;
        float stability = stable;
        [branch] if (!sameTap)
        {
            float2 other = MatchLightingSurface(at,reprojection.depth,n,reprojection.category);
            alignment = other.x;
            stability = LightingStability(other.y,luma);
        }
        if (alignment <= InvalidAlignment) continue;
        const float k = footprint * smoothstep(0.86,0.98,alignment) * stability;
        [branch] if (reuseTaps && k == 0.0) continue;
        float4 priorTap = history;
        [branch] if (!sameTap) priorTap = previousLighting[at];
        if (!all(isfinite(priorTap))) continue;
        sum += priorTap * k;
        if (separate)
        {
            float4 loss = lastOcclusion;
            [branch] if (!sameTap) loss = UnpackRgba8(receiverMaterials[VisibilityIndex(uint2(at),parity ^ 1u)]);
            priorOcclusion += loss*k;
        }
        if (useShort)
        {
            float4 recent = oldFastLighting[at];
            if (HasLightingSample(recent.a) && all(isfinite(recent)))
            {
                // The first innovation is measured against the seed colour.
                recent.a = max(recent.a,0.0);
                shortSum += recent * k;
                shortWeight += k;
            }
        }
        // A fill subtraction in one channel must not raise the outlier
        // threshold for unrelated positive light in the other channels.
        const float3 positive = max(priorTap.rgb, 0.0);
        positiveSum += positive * k;
        secondMoment += dot(positive, positive) * k;
        weight += k;
    }
    const float confidence = trust * smoothstep(0.25, 0.85, weight);
    const float keepGI = min(confidence * lerp(0.94, 0.46, smoothstep(1.5, 14.0, velocity)),
        (changedCoverage & FlagScreenGI) ? 0.25 : 1.0);
    if (weight > 0.25 && isfinite(keepGI))
    {
        // Jitter can flip the nearest shadow tap every frame. Reuse the
        // validated GI footprint, with a short response at moving edges.
        const float priorShadow = sum.w / weight;
        const float edge = smoothstep(0.12, 0.45, abs(sampleValue.w - priorShadow));
        const float keep = min(trust * shadowPersistence,shadowLimit);
        result.w = lerp(result.w, lerp(sampleValue.w, priorShadow, keep * ShadowHistoryWeight(velocity,edge)), confidence);
        if (separate)
            occlusion = lerp(occlusion,FilterReceiverOcclusion(fresh,priorOcclusion/weight,keep),confidence);
        const float3 prior = sum.rgb / weight;
        // A signed direct-light correction can follow a moving shadow on
        // otherwise stationary pavement. Do not retain it for the full GI history.
        const float3 persistence = min(keepGI, 0.72 + 0.28 * step(0.0, min(prior, sampleValue.rgb)));
        const float3 mean = positiveSum / weight;
        const float deviation = sqrt(max(0.0, secondMoment / weight - dot(mean, mean)));
        const float peak = RadiancePeak(mean);
        const float headroom = 0.18 + 3.0 * peak + 4.0 * deviation;
        const float ceiling = peak + headroom * (0.06 / max(0.06, 1.0 - keepGI));
        const float3 incoming = max(sampleValue.rgb, 0.0);
        const float3 bounded = LimitRadiance(incoming, ceiling);
        const float3 incident = min(sampleValue.rgb, 0.0) +
            lerp(incoming, bounded, smoothstep(0.25, 0.85, confidence));
        float3 retained = prior;
        float response = 0.0;
        if (useShort && shortWeight > 0.25)
        {
            // Short mean and noise use the same validated subpixel taps as
            // the slow estimate. Bound the innovation so a moving edge cannot
            // immediately enlarge the interval meant to detect it.
            float4 recent = shortSum / shortWeight;
            float3 delta = clamp(incident, -64.0, 64.0) - recent.rgb;
            float rate = lerp(0.125, 0.5, 1.0 - confidence);
            float3 fast = recent.rgb + rate * delta;
            float floorNoise = 0.006 + 0.04 * RadiancePeak(abs(fast));
            float variance = lerp(recent.w, min(dot(delta,delta) / 3.0,
                2.0 * recent.w + 4.0 * floorNoise * floorNoise), rate);
            fastSample = float4(fast, min(variance, 4096.0));
            float band = floorNoise + 1.6 * sqrt(max(variance, 0.0));
            float3 difference = prior - fast;
            float ratio = RadiancePeak(abs(difference)) / band;
            retained = fast + difference / max(1.0, ratio);
            response = smoothstep(1.0, 3.0, ratio);
        }
        result.rgb = lerp(incident, retained, persistence * (1.0 - 0.65 * response));
    }
    return result;
}
