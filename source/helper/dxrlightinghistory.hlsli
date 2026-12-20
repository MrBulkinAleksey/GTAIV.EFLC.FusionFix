// Half-resolution incident diffuse radiance and fractional occlusion of the already shaded HDR input.
// RGB is signed incident light before receiver albedo. Alpha is the
// temporal mean squared innovation, negative for a missing sample.
RWTexture2D<float4> fastLighting : register(u28);
RWTexture2D<float4> oldFastLighting : register(u29);
RWTexture2D<float4> lightingDelta : register(u9);
RWTexture2D<float4> litComposite : register(u10);
RWTexture2D<float4> previousLighting : register(u13);
RWTexture2D<float4> lightingSurface : register(u14);
RWTexture2D<float4> previousSurface : register(u15);

float3 SurfaceWaveNormal(float2 xy, float3 pos, out float2 nearWake, out float2 ripple);
// Motion is previous minus current UV without jitter. The camera transform
// remains the depth reference and a fallback for invalid object vectors.
float2 PreviousReceiver(uint2 pixel, float4 prev)
{
    const float2 velocity = receiverMotion[pixel];
    if (all(isfinite(velocity)) && all(abs(velocity) <= 1.0))
        return float2(pixel) + 0.5 - jitter + velocity * float2(renderSize) + previousJitter;
    return (prev.xy / prev.w * float2(0.5,-0.5) + 0.5) * float2(renderSize) + previousJitter;
}


int2 PreviousCell(float2 projected)
{
    const uint oldFrame = frame - 1u;
    const float2 offset = float2(oldFrame & 1u, (oldFrame >> 1u) & 1u);
    return int2(floor((projected - offset + 0.5) * 0.5));
}


// Only reuse a confirmed opaque building blocker once. A clear sample always
// traces the whole scene so newly arrived dynamic casters remain visible.
bool ReuseBuildingShadow(uint2 pixel, float3 relativePos, float3 n)
{
    if (!(flags & 0x80000000u) || !(flags & FlagLightingHistory) ||
        !(flags & FlagHistoryValid) || !(frame & 1u)) return false;
    const float4 prev = mul(relativeWorldToPreviousClip, float4(relativePos, 1.0));
    if (prev.w < 15.0) return false;
    const float2 projected = (prev.xy / prev.w * float2(0.5,-0.5) + 0.5) * float2(renderSize) + previousJitter;
    if (length(projected - (float2(pixel) + 0.5)) > 2.0) return false;
    if (length(PreviousReceiver(pixel, prev) - projected) > 0.5 || receiverReactive[pixel] > 0.1) return false;
    const int2 tap = PreviousCell(projected);
    if (any(tap < 0) || any(tap * 2 >= int2(renderSize))) return false;
    const float4 guide = previousSurface[tap];
    return guide.w < 0.0 && abs(guide.z - prev.w) < prev.w * 0.002 &&
        dot(UnpackOctNormal(guide.xy), n) > 0.99;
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
    float2 pixel;
    int2 cell;
    float depth, speed, reactive;
    float2 nearest; // normal agreement and unsigned luminance
};

static const float InvalidAlignment = -2.0;

float LightingStability(float previous, float current)
{
    float difference = abs(previous-current) / max(0.04,max(previous,current));
    return 1.0 - smoothstep(0.12,0.55,difference);
}

float2 MatchLightingSurface(int2 cell, float depth, float3 n)
{
    float4 guide = previousSurface[cell];
    if (!(guide.z > 0.0 && abs(guide.z-depth) <= max(0.06,0.012*depth)))
        return float2(InvalidAlignment,0.0);
    return float2(dot(UnpackOctNormal(guide.xy),n),abs(guide.w));
}

LightingProjection ProjectLighting(uint2 pixel, float3 relative, float3 n)
{
    LightingProjection prior = (LightingProjection)0;
    if (giMode || (flags & FlagLightingHistory)) prior.reactive = receiverReactive[pixel];
    if (!(flags & FlagHistoryValid) || (!(flags & FlagLightingHistory) && giMode != RasterGiReuse)) return prior;
    float4 prev = mul(relativeWorldToPreviousClip,float4(relative,1.0));
    if (!(prev.w > 0.01)) return prior;
    prior.pixel = PreviousReceiver(pixel,prev);
    if (!all(isfinite(prior.pixel))) return prior;
    prior.depth = prev.w;
    prior.speed = length(prior.pixel - (float2(pixel)+0.5));
    prior.cell = PreviousCell(prior.pixel);
    if (all(prior.cell >= 0) && all(prior.cell * 2 < int2(renderSize)))
        prior.nearest = MatchLightingSurface(prior.cell,prior.depth,n);
    return prior;
}

float4 AccumulateLighting(uint2 cell, uint2 pixel, float3 relativePos, float3 n, float4 sampleValue, bool building,
    LightingProjection reprojection, inout float4 occlusion, out float4 fastSample)
{
    const float depth = dot(worldToClip[3].xyz, relativePos);
    const float luma = dot(max(sceneColor[pixel].rgb, 0.0), float3(0.2126, 0.7152, 0.0722));
    lightingSurface[cell] = float4(PackOctNormal(n), depth, building ? -max(luma, 0.0001) : luma);
    fastSample = float4(clamp(sampleValue.rgb, -64.0, 64.0), 0.0);
    if (!reprojection.depth) return sampleValue;
    const float2 projected = reprojection.pixel;
    if (any(projected < 0.0) || any(projected >= float2(renderSize))) return sampleValue;
    const int2 tap = reprojection.cell;
    if (any(tap < 0) || any(tap * 2 >= int2(renderSize))) return sampleValue;
    const float velocity = reprojection.speed;
    const float trust = 1.0 - saturate(reprojection.reactive);
    const float2 nearest = reprojection.nearest;
    const float stable = LightingStability(nearest.y,luma);
    const float4 history = previousLighting[tap];
    float4 result = sampleValue;
    const bool separate = (passOptions.w & HasReceiverMaterials) != 0u;
    const float shadowLimit = !separate && (changedCoverage & FlagScreenAO) ? 0.35 : 1.0;
    const float4 fresh = occlusion;
    float4 lastOcclusion = 0.0;
    if (separate) lastOcclusion = UnpackRgba8(receiverMaterials[VisibilityIndex(uint2(tap),parity ^ 1u)]);
    // Keep the nearest fallback when indirect lighting has no reliable footprint.
    if (nearest.x > InvalidAlignment && all(isfinite(history)))
    {
        const float alignment = smoothstep(0.82,0.97,nearest.x);
        const float keep = alignment * trust * stable * lerp(0.84, 0.46, saturate(velocity / 16.0));
        // Visibility can change even on a stationary, uniformly lit receiver.
        const float edge = smoothstep(0.12, 0.45, abs(sampleValue.w - history.w));
        if (isfinite(keep))
        {
            result.w = lerp(sampleValue.w,history.w,min(keep,shadowLimit)*(1.0-0.55*edge));
            if (separate) occlusion = FilterReceiverOcclusion(fresh,lastOcclusion,keep);
        }
    }
    if (!(flags & (FlagDiffuseGI | FlagEmissive | FlagProbes)) || trust <= 0.0) return result;

    // LightingPixel rotates through a 2x2 quad. Reproject onto the previous
    // sample lattice instead of snapping indirect light to a different cell.
    const uint oldFrame = frame - 1u;
    const float2 offset = float2(oldFrame & 1u, (oldFrame >> 1u) & 1u);
    const float2 coord = (projected - 0.5 - offset) * 0.5;
    float secondMoment = 0.0;
    const int2 base = int2(floor(coord));
    const float2 f = frac(coord);
    float4 sum = 0.0;
    float4 priorOcclusion = 0.0;
    float4 shortSum = 0.0;
    float shortWeight = 0.0;
    float3 positiveSum = 0.0;
    float weight = 0.0;
    const bool reuseTaps = !(disabledOptimizations & DisableLightingTaps);
    [unroll]
    for (int i = 0; i < 4; ++i)
    {
        const int2 corner = int2(i & 1, i >> 1);
        const int2 at = base + corner;
        if (any(at < 0) || any(at * 2 >= int2(renderSize))) continue;
        const float2 w = lerp(1.0 - f, f, float2(corner));
        const float footprint = w.x * w.y;
        if (reuseTaps && footprint == 0.0) continue;
        const bool sameTap = reuseTaps && all(at == tap);
        float alignment = nearest.x;
        float stability = stable;
        [branch] if (!sameTap)
        {
            float2 other = MatchLightingSurface(at,reprojection.depth,n);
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
        if (passOptions.y)
        {
            float4 recent = oldFastLighting[at];
            if (recent.a >= 0.0 && all(isfinite(recent)))
            {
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
        const float keep = min(trust * lerp(0.84, 0.46, saturate(velocity / 16.0)),shadowLimit);
        result.w = lerp(result.w, lerp(sampleValue.w, priorShadow, keep * (1.0 - 0.55 * edge)), confidence);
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
        if (passOptions.y && shortWeight > 0.25 && !(changedCoverage & FlagScreenGI))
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
