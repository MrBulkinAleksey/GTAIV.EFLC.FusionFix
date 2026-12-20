float3 SharpRadiance(uint2 coord)
{
    if (!passOptions.x) return 0.0;
    uint word = mirrorLayer[coord];
    uint3 rgb = uint3(word, word >> 10u, word >> 20u) & 1023u;
    return UnpackCacheHdr(float3(rgb) / 1023.0);
}

// Keep the pane bounce separate from the temporal residual on every
// sampling lattice. Adaptive waves can mix checker and sparse fills.
void StoreFilledReflection(uint2 texel, float rough, float viewDepth, float2 normal, bool hit,
    float hitWeight, float hitSum, float3 sum, float3 sharpSum, bool dynamicTap, bool transientTap)
{
    if (rough >= 0.2) sum += sharpSum;
    else if (passOptions.x && hit && any(sharpSum > 0.0))
    {
        uint3 packed = uint3(round(PackCacheHdr(sharpSum / hitWeight) * 1023.0));
        mirrorLayer[texel] = packed.x | (packed.y << 10) | (packed.z << 20);
    }
    outputReflection[texel] = float4(hit ? sum / hitWeight : 0.0, viewDepth);
    reflectionGuide[texel] = float4(normal, hit ? hitSum / hitWeight : -1.0,
        PackGuideRoughness(rough, dynamicTap, hit && transientTap));
}

void FillCheckerTexel(uint2 texel, int2 pixel, float rough)
{
    bool valid;
    const float3 relativePos = RelativeWorldAt(pixel, valid);
    if (!valid) return;
    const float viewDepth = dot(worldToClip[3].xyz, relativePos);
    if (viewDepth <= 0.01 || viewDepth > 65000.0) return;
    const float tolerance = max(0.08, 0.02 * viewDepth);

    float3 sum = 0.0, sharpSum = 0.0;
    float total = 0.0, hitSum = 0.0, hitWeight = 0.0;
    float2 normal = 0.0;
    bool dynamicTap = false, transientTap = false;
    [unroll]
    for (int i = 0; i < 4; ++i)
    {
        const int2 offset = i < 2 ? int2(i * 2 - 1, 0) : int2(0, i * 2 - 5);
        const int2 tap = int2(texel) + offset;
        if (any(tap < 0) || any(tap >= int2(renderSize))) continue;
        if (reflectionMotion[tap].w < 0.0) continue;
        const float4 value = outputReflection[tap];
        const float4 guide = reflectionGuide[tap];
        if (value.a <= 0.0 || abs(value.a - viewDepth) > tolerance || abs(GuideRoughness(guide.w) - rough) > 0.12 || !all(isfinite(value))) continue;
        if (total == 0.0) normal = guide.xy;
        total += 1.0;
        if (guide.z > 0.0)
        {
            dynamicTap = dynamicTap || guide.w < 0.0;
            transientTap = transientTap || guide.w < -1.0;
            sum += value.rgb;
            // Only mirror taps can carry this layer. Allow FP16 rounding
            // of the guide around the paint cutoff.
            if (GuideRoughness(guide.w) < 0.201) sharpSum += SharpRadiance(tap);
            hitSum += guide.z;
            hitWeight += 1.0;
        }
    }
    if (total <= 0.0) return;
    const bool hit = hitWeight * 2.0 >= total;
    StoreFilledReflection(texel, rough, viewDepth, normal, hit, hitWeight, hitSum, sum, sharpSum, dynamicTap, transientTap);
}

[numthreads(8, 8, 1)]
void FillReflection(uint3 id : SV_DispatchThreadID)
{
    if (!RemapTile(id)) return;
    if (any(id.xy >= renderSize)) return;
    const int stride = -int(reflectionMotion[id.xy].w);
    if (stride <= 0) return;
    const int2 pixel = int2(id.xy);
    const uint receiver = rasterSurfaces[SurfaceIndex(id.xy)];
    if (!(receiver & ReflectSurface)) return;
    const float rough = ReceiverGlossRoughness(receiver);

    if (stride == 1)
    {
        FillCheckerTexel(id.xy, pixel, rough);
        return;
    }

    bool valid;
    const float3 relativePos = RelativeWorldAt(pixel, valid);
    if (!valid) return;
    const float viewDepth = dot(worldToClip[3].xyz, relativePos);
    if (viewDepth <= 0.01 || viewDepth > 65000.0) return;
    const float tolerance = max(0.08, 0.02 * viewDepth);

    const int2 base = int2(id.xy) & ~(stride - 1);
    const float2 f = float2(int2(id.xy) - base) / float(stride);
    float3 sum = 0.0, sharpSum = 0.0;
    float total = 0.0, hitSum = 0.0, hitWeight = 0.0, best = 0.0;
    float2 normal = 0.0;
    bool dynamicTap = false, transientTap = false;
    [unroll]
    for (int i = 0; i < 4; ++i)
    {
        const int2 corner = int2(i & 1, i >> 1);
        const int2 tap = base + corner * stride;
        const float2 weights = lerp(1.0 - f, f, float2(corner));
        const float weight = weights.x * weights.y;
        if (weight <= 0.0 || any(tap >= int2(renderSize))) continue;
        if (reflectionMotion[tap].w < 0.0) continue;
        const float4 value = outputReflection[tap];
        const float4 guide = reflectionGuide[tap];
        if (value.a <= 0.0 || abs(value.a - viewDepth) > tolerance || abs(GuideRoughness(guide.w) - rough) > 0.12 || !all(isfinite(value))) continue;
        total += weight;
        if (weight > best)
        {
            best = weight;
            normal = guide.xy;
        }
        if (guide.z > 0.0)
        {
            dynamicTap = dynamicTap || guide.w < 0.0;
            transientTap = transientTap || guide.w < -1.0;
            sum += value.rgb * weight;
            if (GuideRoughness(guide.w) < 0.201) sharpSum += SharpRadiance(tap) * weight;
            hitSum += guide.z * weight;
            hitWeight += weight;
        }
    }
    if (total <= 0.0) return;
    const bool hit = hitWeight * 2.0 >= total;
    StoreFilledReflection(id.xy, rough, viewDepth, normal, hit, hitWeight, hitSum, sum, sharpSum, dynamicTap, transientTap);
}

// Only current-frame inputs share a footprint. Reprojected history
// and per-object displacement stay in their original coordinate systems.
groupshared float4 temporalColor[100];
groupshared float4 temporalGuide[100];
groupshared float3 temporalNormal[100];

float4 CurrentTap(int2 pixel, int index)
{
    [branch]
    if (disabledOptimizations & DisableTemporalTile) return outputReflection[pixel];
    return temporalColor[index];
}

float4 CurrentGuide(int2 pixel, int index)
{
    [branch]
    if (disabledOptimizations & DisableTemporalTile) return reflectionGuide[pixel];
    return temporalGuide[index];
}

float3 CurrentNormal(float2 encoded, int index)
{
    if (disabledOptimizations & DisableTemporalTile) return UnpackOctNormal(encoded);
    return temporalNormal[index];
}

// Temporal and the upscaler must follow the same virtual point. A zero
// motion tag may carry an emission identifier in xyz, never a translation.
float3 PreviousMirrorPoint(float3 relative, float travel, float3 normal, float4 displacement)
{
    float3 delta = displacement.w > 0.0 ? reflect(displacement.xyz,normal) : 0.0;
    return relative + normalize(relative)*travel + delta;
}

[numthreads(8, 8, 1)]
void Temporal(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex)
{
    const bool dispatched = RemapTile(id);
    const int centreIndex = int(lane / 8u + 1u) * 10 + int(lane % 8u + 1u);
    const bool tiled = !(disabledOptimizations & DisableTemporalTile);
    if (tiled)
    {
        const int2 origin = int2(id.xy & ~7u) - 1;
        for (uint j = lane; j < 100u; j += 64u)
        {
            const int2 p = origin + int2(j % 10u,j / 10u);
            if (!dispatched || any(p < 0) || any(p >= int2(renderSize))) continue;
            const float4 g = reflectionGuide[p];
            temporalColor[j] = outputReflection[p];
            temporalGuide[j] = g;
            temporalNormal[j] = UnpackOctNormal(g.xy);
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if (!dispatched || any(id.xy >= renderSize)) return;
    const uint2 coord = id.xy;
    const float4 current = CurrentTap(int2(coord),centreIndex);
    float4 guide = CurrentGuide(int2(coord),centreIndex);
    const bool transientHit = guide.w < -1.0;
    const bool movingHit = guide.w < 0.0;
    guide.w = GuideRoughness(guide.w);

    float4 color = 0.0;
    float4 geometry = 0.0;

    // A traced miss has no surface radiance to accumulate. Preserve its
    // signed guide for environment validation and resolve the sky in game.
    if (current.a > 0.0 && guide.z < 0.0 && !transientHit)
        geometry = float4(guide.xy, current.a, guide.z);
    else if (current.a > 0.0)
    {
        bool valid;
        const float3 relativePos = RelativeWorldAt(int2(coord), valid);
        float3 previousColor = 0.0;
        float blend = 1.0;
        float motionFactor = 0.0;
        color.a = guide.z > 0.0 ? 1.0 : 0.0;
        geometry = float4(guide.xy, current.a, guide.z);

        // Mirror-image reprojection for smooth receivers, surface reprojection for rough receivers (FEAR ResolveReflection)
        const bool virtualImage = !transientHit && guide.z > 0.0 && guide.w < 0.2;
        float4 objectMotion = reflectionMotion[coord];
        const bool interpolated = objectMotion.w < 0.0;
        // Fill never writes the motion UAV. Follow a matching traced neighbour for checkerboard car hits.
        if (movingHit && !transientHit && virtualImage && objectMotion.w == -1.0)
        {
            float best = max(0.1, guide.z * 0.04);
            [unroll]
            for (int j = 0; j < 4; ++j)
            {
                const int2 side = j < 2 ? int2(j * 2 - 1, 0) : int2(0, j * 2 - 5);
                const int2 tap = int2(coord) + side;
                const int slot = centreIndex + side.y * 10 + side.x;
                if (any(tap < 0) || any(tap >= int2(renderSize))) continue;
                const float4 other = CurrentGuide(tap,slot);
                const float difference = abs(other.z - guide.z);
                if (other.w < 0.0 && difference < best && reflectionMotion[tap].w > 0.0 &&
                    abs(CurrentTap(tap,slot).a - current.a) < max(0.08, current.a * 0.02))
                {
                    best = difference;
                    objectMotion = reflectionMotion[tap];
                }
            }
            // Only -1 checker holes write. Their four axial neighbours have
            // opposite parity and remain read-only until the Filter dispatch.
            if ((flags & FlagEnhancedInputs) && !debugView && objectMotion.w > 0.0)
                reflectionMotion[coord] = objectMotion;
        }
        // A negative hit distance stores the source tag instead of depth.
        // Mixed layers, checker fills and debug colours have no unique source.
        float expectedTag = 0.0;
        if (transientHit)
        {
            geometry.w = TransientEmission;
            if (!debugView && objectMotion.w == 0.0 && objectMotion.x >= FirstControlTag && guide.z > 0.0)
            {
                const uint tag = uint(objectMotion.x);
                geometry.w = -1.0 - float(tag);
                // Re-trace this pixel on the next checker phase, without
                // ever blending a previous flash into the current one.
                if (tag == SirenTag) expectedTag = 0.0;
                else if (tag >= FirstLampTag)
                {
                    const uint lamp = tag - FirstLampTag;
                    const uint oldLamp = lampHistory[lamp >> 2u][lamp & 3u];
                    if (oldLamp != 0u) expectedTag = -1.0 - float(FirstLampTag + oldLamp - 1u);
                }
                else if (tag >= FirstBandTag)
                    expectedTag = geometry.w; // band, revision and visibility must all match
                else
                {
                    const uint index = tag - FirstControlTag;
                    const uint row = index >> 4u;
                    const uint channel = index & 15u;
                    const uint mapping = lensHistory[row >> 2u][row & 3u];
                    const uint oldRow = mapping >> 16u;
                    if (oldRow != 0u && (mapping & (1u << channel)) == 0u)
                        expectedTag = -1.0 - float(FirstControlTag + (oldRow - 1u) * 16u + channel);
                }
            }
        }
        const float3 receiverNormal = CurrentNormal(guide.xy,centreIndex);
        const float3 followed = virtualImage ?
            PreviousMirrorPoint(relativePos,guide.z,receiverNormal,objectMotion) : relativePos;

        if ((flags & FlagHistoryValid) != 0u && valid && (!transientHit || expectedTag < TransientEmission))
        {
            const float4 previous = mul(relativeWorldToPreviousClip, float4(followed, 1.0));
            if (previous.w > 0.01)
            {
                const float2 ndc = previous.xy / previous.w;
                const float2 pixel = (ndc * float2(0.5, -0.5) + 0.5) * float2(renderSize) + previousJitter - 0.5;
                const int2 base = int2(floor(pixel));
                const float2 f = frac(pixel);
                float4 history = 0.0;
                float total = 0.0, hitTotal = 0.0, hitWeight = 0.0;
                [unroll]
                for (int i = 0; i < 4; ++i)
                {
                    const int2 corner = int2(i & 1, i >> 1);
                    const int2 tap = base + corner;
                    if (any(tap < 0) || any(tap >= int2(renderSize))) continue;
                    const float4 old = parity == 0u ? reflectionGeometryA[tap] : reflectionGeometryB[tap];
                    if ((transientHit ? old.w != expectedTag : old.w <= TransientEmission) || old.z <= 0.0 || (!virtualImage && abs(old.z - previous.w) > max(0.08, previous.w * 0.02)) ||
                        dot(receiverNormal, UnpackOctNormal(old.xy)) < 0.94) continue;
                    const bool currentHit = guide.z > 0.0, oldHit = old.w > 0.0;
                    if (!transientHit && currentHit != oldHit) continue;
                    if (!transientHit && currentHit && (movingHit || guide.w < 0.2) &&
                        abs(guide.z - old.w) > max(0.2, min(guide.z, old.w) * 0.08)) continue;
                    const float4 oldColor = parity == 0u ? reflectionHistoryA[tap] : reflectionHistoryB[tap];
                    // A car can move across the receiver with unchanged lights.
                    if (transientHit && (oldColor.a < 0.9 ||
                        RadiancePeak(abs(oldColor.rgb - current.rgb)) > 0.02 + 0.2 * RadiancePeak(current.rgb))) continue;
                    const float2 weights = lerp(1.0 - f, f, float2(corner));
                    const float weight = weights.x * weights.y;
                    history += oldColor * weight;
                    total += weight;
                    if (oldHit)
                    {
                        hitTotal += old.w * weight;
                        hitWeight += weight;
                    }
                }
                if (total > 0.2)
                {
                    const float motionPx = length(pixel - float2(coord));
                    motionFactor = saturate((motionPx - 1.0) / 8.0);
                    blend = lerp(0.65, 0.40, saturate(guide.w * 2.0));
                    blend = lerp(blend, 0.92, motionFactor);
                    if (interpolated)
                        blend *= lerp(0.5, 0.85, motionFactor);
                    if (movingHit && (!virtualImage || objectMotion.w <= 0.0)) blend = max(blend, 0.88);
                    history /= total;
                    previousColor = history.rgb;
                    color.a = lerp(history.a, color.a, blend);
                    if (hitWeight > 0.0 && color.a > 0.08)
                    {
                        const float oldHit = hitTotal / hitWeight;
                        geometry.w = guide.z > 0.0 ? lerp(oldHit, guide.z, blend) : oldHit;
                    }
                }
            }
        }

        // 3x3 neighbourhood variance clamp + relative firefly limit
        const float tolerance = max(0.08, 0.02 * current.a);
        float3 m1 = current.rgb;
        float3 m2 = current.rgb * current.rgb;
        float count = 1.0;
        // Do not include the centre in its own outlier bound.
        float maxNeighbor = 0.0;
        const bool fresh = blend >= 1.0;
        // A fresh smooth or moving hit uses neither the history clamp nor
        // the rough-surface outlier limit.
        [branch]
        if (!tiled || !fresh || (!movingHit && guide.w >= 0.25 && !debugView))
        {
            [unroll]
            for (int y = -1; y <= 1; ++y)
            {
                [unroll]
                for (int x = -1; x <= 1; ++x)
                {
                    if (x == 0 && y == 0) continue;
                    const int2 tap = int2(coord) + int2(x, y);
                    if (any(tap < 0) || any(tap >= int2(renderSize))) continue;
                    const int slot = centreIndex + y * 10 + x;
                    const float4 val = CurrentTap(tap,slot);
                    if (val.a <= 0.0 || abs(val.a - current.a) > tolerance || !all(isfinite(val))) continue;
                    const float4 nearby = CurrentGuide(tap,slot);
                    if ((nearby.w < 0.0) != movingHit || abs(GuideRoughness(nearby.w) - guide.w) > 0.12 ||
                        dot(receiverNormal, CurrentNormal(nearby.xy,slot)) < 0.92 ||
                        (nearby.z > 0.0) != (guide.z > 0.0)) continue;
                    if (guide.w < 0.3 && abs(nearby.z-guide.z) > max(0.25, 0.12*guide.z)) continue;
                    m1 += val.rgb;
                    m2 += val.rgb * val.rgb;
                    count += 1.0;
                    maxNeighbor = max(maxNeighbor, RadiancePeak(val.rgb));
                }
            }
        }
        // Preserve narrow bright sources seen on consecutive frames or on
        // mirror-like surfaces. Reject an isolated rough-ray spike before moments.
        const float reference = max(maxNeighbor, fresh ? 0.0 : RadiancePeak(previousColor));
        const float3 bounded = !movingHit && count >= 5.0 && guide.w >= 0.25 && !debugView
            ? LimitRadiance(current.rgb, max(1.0, 3.0 * reference)) : current.rgb;
        const float3 mean = (m1 - current.rgb + bounded) / count;
        const float3 sigma = sqrt(max(0.0, (m2 - current.rgb * current.rgb + bounded * bounded) / count - mean * mean));
        if (!fresh && count >= 3.0)
        {
            const float sigmaScale = lerp(lerp(1.25, 2.0, saturate(guide.w * 2.0)), 0.75, motionFactor);
            const float3 reach = sigma * sigmaScale + 0.005;
            // Clip along the colour difference to avoid RGB channel shifts.
            const float3 difference = previousColor - mean;
            previousColor = mean + difference / max(1.0, RadiancePeak(abs(difference) / reach));
            if (guide.z > 0.0 && !movingHit && guide.w >= 0.25 && !debugView)
            {
                const float noise = RadiancePeak(sigma) / (0.04 + RadiancePeak(mean));
                const float stable = 1.0 - smoothstep(0.08,0.5,
                    RadiancePeak(abs(previousColor-mean)) / (0.06 + RadiancePeak(mean)));
                blend *= 1.0 - 0.52 * stable * saturate(noise*2.0) * (1.0-motionFactor);
            }
        }
        // Smooth reflections follow light changes separately from diffuse GI.
        // Require neighbourhood support before reacting to a bright, noisy ray.
        if (!fresh && guide.z > 0.0 && guide.w < 0.2 && count >= 3.0)
        {
            float change = RadiancePeak(abs(bounded - previousColor));
            float scale = 0.03 + RadiancePeak(sigma) + 0.15 * RadiancePeak(mean);
            blend = lerp(blend, 1.0, smoothstep(scale, 2.0 * scale, change));
        }
        color.rgb = guide.z > 0.0 || fresh ? lerp(previousColor, bounded, blend) : previousColor;
    }

    if (parity == 0u)
    {
        reflectionHistoryB[coord] = color;
        reflectionGeometryB[coord] = geometry;
    }
    else
    {
        reflectionHistoryA[coord] = color;
        reflectionGeometryA[coord] = geometry;
    }
}

// One 8x8 output tile with a two-texel halo. All lanes participate, including
// padded dispatch groups and lanes outside a partial last tile.
groupshared float4 tileColor[144];
groupshared float4 tileGuide[144];
groupshared float2 tileDepthNormalZ[144];
groupshared uint needHalo;

void LoadFilterTap(uint index, int2 p)
{
    const int2 q = clamp(p, int2(0,0), int2(renderSize) - 1);
    tileColor[index] = parity == 0u ? reflectionHistoryB[q] : reflectionHistoryA[q];
    const float depth = parity == 0u ? reflectionGeometryB[q].z : reflectionGeometryA[q].z;
    float4 guide = reflectionGuide[q];
    float normalZ = 0.0;
    if (!(disabledOptimizations & DisableFilterTile))
    {
        const float3 normal = UnpackOctNormal(guide.xy);
        guide.xy = normal.xy;
        normalZ = normal.z;
    }
    tileDepthNormalZ[index] = float2(depth,normalZ);
    tileGuide[index] = guide;
}

float3 FilterNormal(float2 xy, int index)
{
    if (disabledOptimizations & DisableFilterTile) return UnpackOctNormal(xy);
    return float3(xy,tileDepthNormalZ[index].y);
}

// Bits identify the left, right, top and bottom edges reached by a 5x5 filter.
uint FilterEdges(uint x, uint y, uint upper)
{
    return (x < 2u ? 1u : x >= upper ? 2u : 0u) |
           (y < 2u ? 4u : y >= upper ? 8u : 0u);
}

[numthreads(8, 8, 1)]
void Filter(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex)
{
    const bool dispatched = RemapTile(id);
    const int2 origin = int2(id.xy & ~7u) - 2;
    const int centreIndex = int(lane / 8u + 2u) * 12 + int(lane % 8u + 2u);
    if (lane == 0u) needHalo = 0u;
    LoadFilterTap(uint(centreIndex), int2(id.xy));
    GroupMemoryBarrierWithGroupSync();
    const bool spatial = dispatched && all(id.xy < renderSize) && tileGuide[centreIndex].w >= 0.25 &&
        tileColor[centreIndex].a > 0.08 && tileDepthNormalZ[centreIndex].x > 0.0;
    const uint edges = (disabledOptimizations & DisableFilterTile) ? 15u : FilterEdges(lane % 8u,lane / 8u,6u);
    const uint waveEdges = WaveActiveBitOr(spatial ? edges : 0u);
    if (waveEdges && WaveIsFirstLane()) InterlockedOr(needHalo,waveEdges);
    GroupMemoryBarrierWithGroupSync();
    if (needHalo != 0u)
    {
        // Four full rows and two columns on each side of the eight interior rows.
        for (uint j = lane; j < 80u; j += 64u)
        {
            const uint x = j < 48u ? j % 12u : (j % 4u) + ((j & 2u) ? 8u : 0u);
            const uint y = j < 48u ? j / 12u + (j >= 24u ? 8u : 0u) : 2u + (j - 48u) / 4u;
            // Corner samples require both adjacent edges. The union can
            // overfetch corners but never drops a tap requested by a lane.
            const uint required = FilterEdges(x,y,10u);
            if ((needHalo & required) == required)
                LoadFilterTap(y * 12u + x, origin + int2(x, y));
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (!dispatched || any(id.xy >= renderSize)) return;
    const uint2 coord = id.xy;
    // Temporal has consumed the rigid displacement. Reuse its texture for previous-current UV.
    const bool enhanced = (flags & FlagEnhancedInputs) != 0u;
    const bool overlay = tileGuide[centreIndex].w < -1.0;
    const float4 displacement = (enhanced || overlay || debugView >= 6u) ? reflectionMotion[coord] : 0.0;
    if (enhanced) reflectionMotion[coord] = 0.0;
    if (all(coord == 0u))
    {
        outputReflection[coord] = float4(frame & 2047u, (frame >> 11) & 2047u, frame >> 22, 0.0);
        return;
    }
    const float4 centre = tileColor[centreIndex];
    const float depthC = tileDepthNormalZ[centreIndex].x;
    if (depthC <= 0.0)
    {
        outputReflection[coord] = 0.0;
        return;
    }
    if (debugView == 7u)
    {
        outputReflection[coord] = float4(displacement.xyz, depthC);
        return;
    }
    if (debugView == 6u)
    {
        const float tag = displacement.z;
        const float3 tint = tag == 4 ? float3(0,1,1) : tag == 3 ? float3(0,1,0) :
            tag == 2 ? float3(1,0.6,0) : tag == 1 ? float3(1,0,0) : float3(0.08,0.08,0.08);
        outputReflection[coord] = float4(tint, depthC);
        return;
    }
    if (centre.a <= 0.08)
    {
        // The distant sky has angular motion only. Camera translation
        // must not drag it across a smooth receiver.
        if (enhanced && (flags & FlagHistoryValid) && tileGuide[centreIndex].z < 0.0)
        {
            bool skyValid;
            float3 relative = RelativeWorldAt(int2(coord), skyValid);
            float4 clip = mul(relativeWorldToPreviousClip, float4(relative, 0.0));
            if (skyValid && clip.w > 0.01)
            {
                float2 oldUv = clip.xy / clip.w * float2(0.5,-0.5) + 0.5;
                float2 nowUv = (float2(coord) + 0.5 - jitter) / float2(renderSize);
                if (all(oldUv >= 0.0) && all(oldUv <= 1.0))
                    reflectionMotion[coord] = float4(oldUv - nowUv, 0.0, saturate(1.0 - 4.0 * GuideRoughness(tileGuide[centreIndex].w)));
            }
        }
        // Negative alpha encodes a traced sky miss at depthC (distinct from 0 = untraced/disoccluded).
        outputReflection[coord] = float4(0.0, 0.0, 0.0, -depthC);
        return;
    }

    float4 guide = tileGuide[centreIndex];
    const bool movingHit = guide.w < 0.0;
    guide.w = GuideRoughness(guide.w);
    const float3 normal = FilterNormal(guide.xy,centreIndex);
    if (enhanced && (flags & FlagHistoryValid) && guide.z > 0.0 && guide.w < 0.25 && (!movingHit || displacement.w > 0.0))
    {
        bool valid;
        const float3 relativePos = RelativeWorldAt(int2(coord), valid);
        const float3 virtualPos = PreviousMirrorPoint(relativePos,guide.z,normal,displacement);
        const float4 old = mul(relativeWorldToPreviousClip, float4(virtualPos, 1.0));
        if (valid && old.w > 0.01)
        {
            const float2 prevUv = old.xy / old.w * float2(0.5, -0.5) + 0.5;
            const float2 nowUv = (float2(coord) + 0.5 - jitter) / float2(renderSize);
            if (all(prevUv >= 0.0) && all(prevUv <= 1.0))
                reflectionMotion[coord] = float4(prevUv - nowUv, 0.0, saturate(1.0 - guide.w * 4.0));
        }
    }
    const float spread = 0.5 + 0.75 * guide.w;
    const float tolerance = max(0.08, 0.02 * depthC);
    float3 sum = centre.rgb;
    float weight = 1.0;

    [branch]
    if (!movingHit && guide.w >= 0.25)
    {
        bool smallKernel = false;
        if ((flags & FlagFilter) && (flags & FlagHistoryValid) && centre.a > 0.96)
        {
            const float4 old = parity == 0u ? reflectionHistoryA[coord] : reflectionHistoryB[coord];
            const float4 oldGeo = parity == 0u ? reflectionGeometryA[coord] : reflectionGeometryB[coord];
            const float delta = RadiancePeak(abs(centre.rgb - old.rgb)) / (0.05 + RadiancePeak(centre.rgb));
            if (old.a > 0.96 && abs(oldGeo.z - depthC) < tolerance && dot(normal, UnpackOctNormal(oldGeo.xy)) > 0.98)
            {
                smallKernel = delta < 0.06;
                if (delta < 0.005 && guide.w < 0.35)
                {
                    outputReflection[coord] = float4(min(centre.rgb, 8.0), depthC);
                    return;
                }
            }
        }
        // Separable Gaussian factors. One exponential per pixel.
        const float g = exp(-0.5 / (spread * spread));
        const float gauss[3] = { 1.0, g, g*g*g*g };
        // Keep only one row of taps live at once.
        [loop]
        for (int y = -2; y <= 2; ++y)
        {
            if (smallKernel && abs(y) > 1) continue;
            [unroll]
            for (int x = -2; x <= 2; ++x)
            {
                if (x == 0 && y == 0) continue;
                const int2 tap = int2(coord) + int2(x, y);
                if (any(tap < 0) || any(tap >= int2(renderSize))) continue;
                if (smallKernel && abs(x) > 1) continue;
                const int k = centreIndex + y * 12 + x;
                const float4 value = tileColor[k];
                const float depthT = tileDepthNormalZ[k].x;
                if (value.a <= 0.08 || depthT <= 0.0 || abs(depthT - depthC) > tolerance) continue;
                const float4 other = tileGuide[k];
                if (abs(GuideRoughness(other.w) - guide.w) > 0.12 || dot(normal, FilterNormal(other.xy,k)) < 0.9) continue;
                if (other.w < 0.0 || (other.z > 0.0) != (guide.z > 0.0)) continue;
                const float minRange = (qualityFlags & DisableCloseReflection) ? 0.35 : 0.09;
                const float range = abs(other.z-guide.z) / max(minRange,guide.z * (0.1+guide.w));
                const float w = gauss[abs(x)] * gauss[abs(y)] * value.a / (1.0+range*range);
                sum += value.rgb * w;
                weight += w;
            }
        }
    }
    // Bound each sample before the game reprojects it. Ordinary surfaces
    // retain the SSR ceiling. Native stop lamps can exceed 20 in this buffer.
    const float ceiling = overlay && displacement.w == 0.0 ? clamp(displacement.y, 8.0, 32.0) : 8.0;
    outputReflection[coord] = float4(min(sum / weight + SharpRadiance(coord), ceiling), depthC);
}
