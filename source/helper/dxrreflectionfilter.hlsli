float3 SharpRadiance(uint2 coord, float roughness)
{
    [branch] if (!passOptions.x || !SupportsSharpLayer(roughness)) return 0.0;
    return UnpackCacheHdr10(mirrorLayer[coord]);
}

// Keep the pane bounce separate from the temporal residual on every
// sampling lattice. Adaptive waves can mix checker and sparse fills.
void StoreFilledReflection(uint2 texel, float rough, float viewDepth, float2 normal, bool hit,
    float hitWeight, float hitSum, float3 sum, float3 sharpSum, bool dynamicTap, bool transientTap)
{
    if (!SupportsSharpLayer(rough)) sum += sharpSum;
    else if (passOptions.x && hit)
    {
        // Gather did not touch this hole. Write zero for a smooth hit
        // without sharp neighbours so old highlights cannot leak through.
        mirrorLayer[texel] = PackCacheHdr10(sharpSum / hitWeight);
    }
    outputReflection[texel] = float4(hit ? sum / hitWeight : 0.0, viewDepth);
    reflectionGuide[texel] = float4(normal, hit ? hitSum / hitWeight : -1.0,
        PackGuideRoughness(rough, dynamicTap, hit && transientTap));
}

// Fill and Temporal must agree on every scratch read, including the
// gloss interval where only the upscaler follows the virtual image.
bool NeedsFilledMotion(float roughness, bool moving, bool emission)
{
    return moving && !emission && (flags & FlagHistoryValid) &&
        (SupportsSharpLayer(roughness) || ((flags & FlagEnhancedInputs) && roughness < ReflectionMotionRange));
}

int2 FillTap(int2 pixel, int2 base, int stride, int i)
{
    if (stride == 1)
        return pixel + (i < 2 ? int2(i * 2 - 1, 0) : int2(0, i * 2 - 5));
    return base + int2(i & 1, i >> 1) * stride;
}

bool FillFromLattice(uint2 coord, int stride, float rough, float viewDepth,
    bool preserve, float2 normal, out bool sparseNeighbour)
{
    sparseNeighbour = false;
    const float tolerance = max(0.08, 0.02 * viewDepth);

    // A checker hole has four equal axial taps. A sparse lattice uses
    // bilinear weights at its four corners. Both read traced pixels only.
    const int2 base = int2(coord) & ~(stride - 1);
    const float2 f = float2(int2(coord) - base) / float(stride);
    float3 sum = 0.0, sharpSum = 0.0, glowSum = 0.0;
    float total = 0.0, hitSum = 0.0, hitWeight = 0.0, best = 0.0;
    float3 receiver = 0.0;
    if (preserve) receiver = UnpackOctNormal(normal);
    bool dynamicTap = false, transientTap = false;
    float4 motionDepth = 0.0;
    [unroll]
    for (int i = 0; i < 4; ++i)
    {
        const int2 corner = int2(i & 1, i >> 1);
        const int2 tap = FillTap(int2(coord),base,stride,i);
        const float2 weights = lerp(1.0 - f, f, float2(corner));
        const float weight = stride == 1 ? 1.0 : weights.x * weights.y;
        if (weight <= 0.0 || any(tap < 0) || any(tap >= int2(renderSize))) continue;
        const float motionTag = reflectionMotion[tap].w;
        if (motionTag < 0.0)
        {
            sparseNeighbour = sparseNeighbour || motionTag <= -2.0;
            continue;
        }
        const float4 value = outputReflection[tap];
        const float4 guide = reflectionGuide[tap];
        const float tapRoughness = GuideRoughness(guide.w);
        if (value.a <= 0.0 || abs(value.a - viewDepth) > tolerance || abs(tapRoughness - rough) > 0.12 || !all(isfinite(value))) continue;
        if (preserve && !CompatibleFillNormal(dot(receiver,UnpackOctNormal(guide.xy)))) continue;
        total += weight;
        if (!preserve && weight > best)
        {
            best = weight;
            normal = guide.xy;
        }
        if (guide.z > 0.0)
        {
            if (guide.w < 0.0 && motionTag > 0.0) motionDepth[i] = guide.z;
            dynamicTap = dynamicTap || guide.w < 0.0;
            transientTap = transientTap || guide.w < -1.0;
            sum += value.rgb * weight;
            sharpSum += SharpRadiance(tap, tapRoughness) * weight;
            hitSum += guide.z * weight;
            hitWeight += weight;
        }
        else if (guide.z == SkyGlow) glowSum += value.rgb * weight;
    }
    if (total <= 0.0) return false;
    const bool hit = hitWeight * 2.0 >= total;
    // A glow does not vote for solid geometry. Include clear neighbours
    // in the denominator so a single faint tap cannot expand to a disc.
    if (!hit && any(glowSum > 0.0))
    {
        outputReflection[coord] = float4(glowSum / total,viewDepth);
        reflectionGuide[coord] = float4(normal,SkyGlow,PackGuideRoughness(rough,true,true));
        return true;
    }
    // Keep reflectionMotion read-only during Fill. Temporal consumes the
    // selected displacement before replacing this pixel with its geometry.
    [branch] if (hit && NeedsFilledMotion(rough,dynamicTap,transientTap))
    {
        const int donor = FillMotionDonor(hitSum / hitWeight,motionDepth.x,motionDepth.y,motionDepth.z,motionDepth.w);
        float4 displacement = 0.0;
        [branch] if (donor >= 0)
            displacement = reflectionMotion[FillTap(int2(coord),base,stride,donor)];
        currentReflectionGeometry[coord] = displacement;
    }
    StoreFilledReflection(coord, rough, viewDepth, normal, hit, hitWeight, hitSum, sum, sharpSum, dynamicTap, transientTap);
    return true;
}

[numthreads(8, 8, 1)]
void FillReflection(uint3 id : SV_DispatchThreadID)
{
    if (!RemapTile(id)) return;
    if (any(id.xy >= renderSize)) return;
    const float4 request = reflectionMotion[id.xy];
    const int stride = -int(request.w);
    if (stride <= 0) return;
    const float rough = request.x / 255.0;
    const bool preserve = PreserveFillNormal(rough,qualityFlags);
    float2 normal = 0.0;
    [branch] if (preserve) normal = reflectionGuide[id.xy].xy;
    bool sparseNeighbour;
    if (FillFromLattice(id.xy,stride,rough,request.y,preserve,normal,sparseNeighbour)) return;
    // At a rate boundary all four axial rays can be holes themselves.
    // Retry once with traced diagonals, never with another lane's fill.
    [branch] if (RetryCheckerFill(id.x,id.y,stride,preserve,sparseNeighbour))
    {
        bool ignored;
        if (FillFromLattice(id.xy,2,rough,request.y,true,normal,ignored)) return;
    }
    // Temporal fallback: if spatial lattice reconstruction finds no compatible neighbour
    // (e.g. thin window frames on a building facade), reuse depth-matched prior frame
    // instead of leaving a black hole that flickers across checkerboard phases.
    if (flags & FlagHistoryValid)
    {
        const float4 prevGuide = previousReflectionGeometry[id.xy];
        const float4 prevColor = previousReflectionColor[id.xy];
        if (all(isfinite(prevGuide)) && all(isfinite(prevColor)) &&
            prevGuide.z > 0.0 && abs(prevGuide.z - request.y) < max(0.12, 0.03 * request.y))
        {
            outputReflection[id.xy] = float4(prevColor.rgb, request.y);
            reflectionGuide[id.xy] = float4(preserve ? normal : prevGuide.xy, prevGuide.w,
                PackGuideRoughness(rough, false, false));
        }
    }
}

// Only current-frame inputs share a footprint. Reprojected history
// and per-object displacement stay in their original coordinate systems.
groupshared float4 temporalColor[100];
groupshared float4 temporalGuide[100];
groupshared float temporalNormalZ[100];

// History stores the original octahedral pair. Neighbours only use the
// decoded normal, so reuse the guide's first two components for it.
float4 CacheTemporalTap(int index, float4 color, float4 guide)
{
    const float3 normal = UnpackOctNormal(guide.xy);
    guide.xy = normal.xy;
    temporalColor[index] = color;
    temporalGuide[index] = guide;
    temporalNormalZ[index] = normal.z;
    return guide;
}

float4 CurrentTap(int2 pixel, int index)
{
    return temporalColor[index];
}

float4 CurrentGuide(int2 pixel, int index)
{
    return temporalGuide[index];
}

float3 CurrentNormal(float2 xy, int index)
{
    return float3(xy,temporalNormalZ[index]);
}

static const int2 VirtualNeighbours[4] = {int2(-1,0),int2(1,0),int2(0,-1),int2(0,1)};

// Only use the existing shared tile, including its one-pixel apron.
float FilterVirtualTravel(int2 coord, int centre, float eyeRange, float depth, float4 guide, float3 normal)
{
    float sum = 4.0 * guide.z, weight = 4.0;
    [unroll]
    for (int i = 0; i < 4; ++i)
    {
        const int2 stepXY = VirtualNeighbours[i];
        const int2 p = coord + stepXY;
        if (any(p < 0) || any(p >= int2(renderSize))) continue;
        const int slot = centre + stepXY.y * 10 + stepXY.x;
        const float4 tap = temporalGuide[slot];
        const float z = temporalColor[slot].a;
        if (tap.w < 0.0 || abs(tap.w-guide.w) > 0.08 || !(z > 0.0) ||
            abs(z-depth) > 0.015*depth || dot(normal,float3(tap.xy,temporalNormalZ[slot])) < 0.97) continue;
        const float w = VirtualTravelWeight(eyeRange,guide.z,tap.z);
        if (w > 0.0) sum += tap.z * w;
        weight += w;
    }
    return sum / weight;
}

// Temporal and the upscaler must follow the same virtual point. A zero
// motion tag may carry an emission identifier in xyz, never a translation.
float3 PreviousMirrorPoint(float3 relative, float travel, float3 normal, float4 displacement)
{
    return VirtualReflectionPoint(relative,normalize(relative),travel,normal,
        displacement.w > 0.0 ? displacement.xyz : 0.0);
}

// Upscaler motion omits jitter. Validate the projected point before
// adding the previous jitter used for sampling the reflection history.
float4 ProjectedReflectionMotion(float2 nowUv, float2 oldUv, float roughness)
{
    if (!InsideRaster(oldUv.x, oldUv.y, 1u, 1u)) return 0.0;
    return float4(oldUv - nowUv, 0.0, ReflectionMotionConfidence(roughness));
}

[numthreads(8, 8, 1)]
void Temporal(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex)
{
    const bool dispatched = RemapTile(id);
    const int centreIndex = int(lane / 8u + 1u) * 10 + int(lane % 8u + 1u);
    const uint2 coord = id.xy;
    const bool inside = dispatched && all(coord < renderSize);
    float4 current = 0.0, guide = 0.0;
    if (inside)
    {
        current = outputReflection[coord];
        guide = reflectionGuide[coord];
    }
    const float2 encodedNormal = guide.xy;
    if (inside) guide = CacheTemporalTap(centreIndex,current,guide);
    if (dispatched && lane < 36u)
    {
        const TileBorderTap tap = ReflectionBorder(lane,1u);
        const int2 p = int2(coord & ~7u) - 1 + int2(tap.x,tap.y);
        if (all(p >= 0) && all(p < int2(renderSize)))
            CacheTemporalTap(int(tap.y * 10u + tap.x),outputReflection[p],reflectionGuide[p]);
    }
    GroupMemoryBarrierWithGroupSync();
    if (!inside) return;
    const bool transientHit = guide.w < -1.0;
    const bool movingHit = guide.w < 0.0;
    guide.w = GuideRoughness(guide.w);

    float4 color = 0.0;
    float4 geometry = 0.0;

    // A traced miss has no surface radiance to accumulate. Preserve its
    // signed guide for environment validation and resolve the sky in game.
    if (current.a > 0.0 && guide.z == SkyGlow)
    {
        color.rgb = current.rgb;
        geometry = float4(encodedNormal,current.a,TransientEmission);
    }
    else if (current.a > 0.0 && guide.z < 0.0 && !transientHit)
        geometry = float4(encodedNormal, current.a, guide.z);
    else if (current.a > 0.0)
    {
        float3 previousColor = 0.0;
        float blend = 1.0;
        float motionFactor = 0.0;
        color.a = guide.z > 0.0 ? 1.0 : 0.0;
        geometry = float4(encodedNormal, current.a, guide.z);

        // Mirror-image reprojection for smooth receivers, surface reprojection for rough receivers (FEAR ResolveReflection)
        // Roughness byte 51 can round to either side of 0.2 depending on
        // the motion tag packed into the same half. Match the trace pass.
        const bool smoothReceiver = SupportsSharpLayer(guide.w);
        const bool virtualImage = ProjectsMirrorImage(guide.z,guide.w,transientHit);
        float4 objectMotion = reflectionMotion[coord];
        const bool interpolated = objectMotion.w < 0.0;
        const float3 receiverNormal = CurrentNormal(guide.xy,centreIndex);
        [branch] if (interpolated && NeedsFilledMotion(guide.w,movingHit,transientHit))
            objectMotion = currentReflectionGeometry[coord];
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
        [branch] if ((flags & FlagHistoryValid) && (!transientHit || expectedTag < TransientEmission))
        {
            bool valid;
            const float3 relativePos = RelativeWorldAt(int2(coord), valid);
            const bool exportHit = (flags & FlagEnhancedInputs) && ExportsHitMotion(guide.z,guide.w,transientHit);
            float travel = guide.z;
            [branch] if (valid && !movingHit && (virtualImage || exportHit))
                travel = FilterVirtualTravel(int2(coord),centreIndex,length(relativePos),current.a,guide,receiverNormal);
            const float3 mirrored = valid && (virtualImage || exportHit) ?
                PreviousMirrorPoint(relativePos,travel,receiverNormal,objectMotion) : relativePos;
            const float3 followed = virtualImage ? mirrored : relativePos;
            const float4 previous = mul(relativeWorldToPreviousClip, float4(followed, 1.0));
            const float2 oldUv = PreviousUV(previous);
            // Glossy hits outside the mirror range follow the receiver for
            // history, but export virtual motion. Reuse the reconstructed
            // position and displacement before either leaves this pass.
            [branch] if (exportHit)
            {
                const float2 nowUv = UnjitteredUV(float2(coord) + 0.5);
                float4 motion = 0.0;
                [branch] if (valid && (!movingHit || objectMotion.w > 0.0))
                {
                    float2 motionUv = oldUv;
                    float motionDepth = previous.w;
                    [branch] if (!virtualImage)
                    {
                        const float4 clip = mul(relativeWorldToPreviousClip,float4(mirrored,1.0));
                        motionUv = PreviousUV(clip);
                        motionDepth = clip.w;
                    }
                    if (motionDepth > 0.01) motion = ProjectedReflectionMotion(nowUv,motionUv,guide.w);
                }
                reflectionMotion[coord] = motion;
            }
            // Only a surface lookup follows receiver motion. A mirror
            // already follows the virtual hit and its rigid displacement.
            float2 projected = PreviousRasterFromUV(oldUv);
            float expectedDepth = previous.w;
            float driftSquared = 0.0;
            [branch] if (!virtualImage)
            {
                const ReceiverHistory surface = ProjectReceiverHistory(coord,projected,previous.w,current.a);
                projected = surface.pixel;
                expectedDepth = surface.depth;
                driftSquared = surface.driftSquared;
            }
            // A partial bilinear footprint can still reach the last column
            // after the reflected point has already left the image.
            if (valid && previous.w > 0.01 && InsidePreviousRaster(projected))
            {
                const float2 pixel = projected - 0.5;
                const int2 base = int2(floor(pixel));
                const float2 f = frac(pixel);
                float4 history = 0.0;
                // All accepted taps match the centre's hit class. Emission
                // tags are negative and must never become averaged distances.
                const bool distanceHistory = !transientHit && guide.z > 0.0;
                // Parallel receivers can have identical normals and ray lengths
                // at different depths. Compare the old virtual image in view Z.
                float depthPerMetre = 0.0;
                float angularTrust = 1.0;
                if (virtualImage)
                {
                    const float3 oldRay = followed + (EyePosition() - historyEye);
                    const float invLength = rsqrt(max(1e-8,dot(oldRay,oldRay)));
                    depthPerMetre = previous.w * invLength;
                    const float alignment = dot(normalize(relativePos),oldRay*invLength);
                    angularTrust = ViewHistoryTrust(alignment,guide.w);
                }
                float total = 0.0, hitTotal = 0.0;
                [unroll]
                for (int i = 0; i < 4; ++i)
                {
                    const int2 corner = int2(i & 1, i >> 1);
                    const int2 tap = base + corner;
                    if (any(tap < 0) || any(tap >= int2(renderSize))) continue;
                    const float2 weights = lerp(1.0 - f, f, float2(corner));
                    const float weight = weights.x * weights.y;
                    if (weight <= 0.0) continue;
                    const float4 old = previousReflectionGeometry[tap];
                    if ((transientHit ? old.w != expectedTag : EmissionHistory(old.w)) ||
                        (old.w > 0.0) != distanceHistory ||
                        !MatchesReflectionDepth(old.z,old.w,expectedDepth,depthPerMetre) ||
                        dot(receiverNormal, UnpackOctNormal(old.xy)) < 0.94) continue;
                    if (distanceHistory && (movingHit || smoothReceiver) &&
                        abs(guide.z - old.w) > max(0.2, min(guide.z, old.w) * 0.08)) continue;
                    const float4 oldColor = previousReflectionColor[tap];
                    // A car can move across the receiver with unchanged lights.
                    if (transientHit && (oldColor.a < 0.9 ||
                        RadiancePeak(abs(oldColor.rgb - current.rgb)) > 0.02 + 0.2 * RadiancePeak(current.rgb))) continue;
                    history += oldColor * weight;
                    total += weight;
                    hitTotal += old.w * weight;
                }
                if (total > 0.2)
                {
                    const float motionPx = ReceiverHistorySpeed(coord,projected,driftSquared);
                    motionFactor = saturate((motionPx - 1.0) / 8.0);
                    blend = lerp(0.65, 0.40, saturate(guide.w * 2.0));
                    blend = lerp(blend, 0.92, motionFactor);
                    if (interpolated)
                        blend *= lerp(0.5, 0.85, motionFactor);
                    if (movingHit && (!virtualImage || objectMotion.w <= 0.0)) blend = max(blend, 0.88);
                    blend = lerp(1.0,blend,angularTrust);
                    history /= total;
                    previousColor = history.rgb;
                    color.a = lerp(history.a, color.a, blend);
                    if (distanceHistory && color.a > 0.08)
                        geometry.w = lerp(hitTotal / total, guide.z, blend);
                }
            }
        }

        // 3x3 neighbourhood variance clamp + relative firefly limit
        const float tolerance = max(0.08, 0.02 * current.a);
        // Accumulate neighbours first. Subtracting a bright centre's square
        // after summation can erase the variance of the dimmer samples.
        float3 m1 = 0.0;
        float3 m2 = 0.0;
        float count = 1.0;
        // Do not include the centre in its own outlier bound.
        float maxNeighbor = 0.0;
        const bool fresh = blend >= 1.0;
        // A fresh smooth or moving hit uses neither the history clamp nor
        // the rough-surface outlier limit.
        [branch]
        if (!fresh || (!movingHit && guide.w >= 0.25 && !debugView))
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
                        !CompatibleFillNormal(dot(receiverNormal, CurrentNormal(nearby.xy,slot))) ||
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
        [branch] if (!fresh && count >= 3.0)
        {
            const float invCount = rcp(count);
            const float3 mean = (m1 + bounded) * invCount;
            const float3 sigma = sqrt(max(0.0, (m2 + bounded * bounded) * invCount - mean * mean));
            const float meanPeak = RadiancePeak(mean);
            const float sigmaPeak = RadiancePeak(sigma);
            const float sigmaScale = lerp(lerp(1.25, 2.0, saturate(guide.w * 2.0)), 0.75, motionFactor);
            const float3 reach = sigma * sigmaScale + 0.005;
            // Clip along the colour difference to avoid RGB channel shifts.
            const float3 difference = previousColor - mean;
            previousColor = mean + difference / max(1.0, RadiancePeak(abs(difference) / reach));
            if (guide.z > 0.0 && !movingHit && guide.w >= 0.25 && !debugView)
            {
                const float noise = sigmaPeak / (0.04 + meanPeak);
                const float stable = 1.0 - smoothstep(0.08,0.5,
                    RadiancePeak(abs(previousColor-mean)) / (0.06 + meanPeak));
                blend *= 1.0 - 0.52 * stable * saturate(noise*2.0) * (1.0-motionFactor);
            }
            // Smooth reflections follow light changes separately from diffuse GI.
            else if (guide.z > 0.0 && smoothReceiver)
            {
                const float change = RadiancePeak(abs(bounded - previousColor));
                const float scale = 0.03 + sigmaPeak + 0.15 * meanPeak;
                blend = lerp(blend, 1.0, smoothstep(scale, 2.0 * scale, change));
            }
        }
        color.rgb = guide.z > 0.0 || fresh ? lerp(previousColor, bounded, blend) : previousColor;
    }

    currentReflectionColor[coord] = color;
    currentReflectionGeometry[coord] = geometry;
}

// One 8x8 output tile with a two-texel halo. All lanes participate, including
// padded dispatch groups and lanes outside a partial last tile.
groupshared float4 tileColor[144];
groupshared float4 tileGuide[144];
groupshared float2 tileDepthNormalZ[144];
groupshared uint needHalo;

bool LoadFilterTap(uint index, int2 q)
{
    // Reject outside taps once per tile. The same zero confidence and
    // depth exclude them from every kernel, even on a partial last tile.
    [branch] if (any(uint2(q) >= renderSize))
    {
        tileColor[index] = 0.0;
        tileDepthNormalZ[index] = 0.0;
        tileGuide[index] = 0.0;
        return false;
    }
    const float4 color = currentReflectionColor[q];
    tileColor[index] = color;
    const float depth = currentReflectionGeometry[q].z;
    float4 guide = reflectionGuide[q];
    const bool hit = color.a > 0.08 && depth > 0.0;
    float normalZ = 0.0;
    [branch] if (hit && SpatialNormalNeeded(guide.w))
    {
        const float3 normal = UnpackOctNormal(guide.xy);
        guide.xy = normal.xy;
        normalZ = normal.z;
    }
    tileDepthNormalZ[index] = float2(depth,normalZ);
    tileGuide[index] = guide;
    return hit && guide.w >= SpatialRoughness;
}

float3 FilterNormal(float2 xy, int index)
{
    return float3(xy,tileDepthNormalZ[index].y);
}

// Sky rays skip the temporal hit path and project without translation.
float4 SkyReflectionMotion(uint2 coord, float roughness)
{
    const float2 nowUv = UnjitteredUV(float2(coord) + 0.5);
    bool valid;
    const float3 relative = ViewRay(nowUv,valid);
    if (!valid) return 0.0;
    const float4 clip = mul(relativeWorldToPreviousClip, float4(relative,0.0));
    if (!(clip.w > 0.01)) return 0.0;
    return ProjectedReflectionMotion(nowUv,PreviousUV(clip),roughness);
}

[numthreads(8, 8, 1)]
void Filter(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex)
{
    const bool dispatched = RemapTile(id);
    const int2 origin = int2(id.xy & ~7u) - 2;
    const int centreIndex = int(lane / 8u + 2u) * 12 + int(lane % 8u + 2u);
    if (lane == 0u) needHalo = 0u;
    bool spatial = false;
    if (dispatched) spatial = LoadFilterTap(uint(centreIndex), int2(id.xy));
    GroupMemoryBarrierWithGroupSync();
    const uint footprint = FilterBorderMask(lane % 8u, lane / 8u);
    const uint waveEdges = WaveActiveBitOr(spatial ? footprint : 0u);
    if (waveEdges && WaveIsFirstLane()) InterlockedOr(needHalo,waveEdges);
    GroupMemoryBarrierWithGroupSync();
    if (needHalo != 0u)
    {
        // Four full rows and two columns on each side of the eight interior rows.
        for (uint j = lane; j < 80u; j += 64u)
        {
            const TileBorderTap tap = ReflectionBorder(j,2u);
            // A tap must be in both a requested row and a requested column.
            // Their union may cover extra intersections across lanes.
            const uint required = FilterTapMask(tap.x,tap.y);
            if ((needHalo & required) == required)
                LoadFilterTap(tap.y * 12u + tap.x, origin + int2(tap.x,tap.y));
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (!dispatched || any(id.xy >= renderSize)) return;
    const uint2 coord = id.xy;
    const float4 centre = tileColor[centreIndex];
    const float depthC = tileDepthNormalZ[centreIndex].x;
    const bool stamp = all(coord == 0u);
    const bool enhanced = (flags & FlagEnhancedInputs) != 0u;
    if (stamp || !(depthC > 0.0))
    {
        if (enhanced) reflectionMotion[coord] = 0.0;
        outputReflection[coord] = stamp ? float4(PackReflectionStamp(frame).rgb, 0.0) : 0.0;
        return;
    }

    float4 guide = tileGuide[centreIndex];
    const bool movingHit = guide.w < 0.0;
    const bool overlay = guide.w < -1.0;
    guide.w = GuideRoughness(guide.w);
    const bool miss = !(centre.a > 0.08);
    const bool exported = !miss && (flags & FlagHistoryValid) && ExportsHitMotion(guide.z,guide.w,overlay);
    // Only lens radiance and diagnostic views still need the metadata.
    float4 displacement = 0.0;
    [branch] if ((!miss && overlay) || debugView == 6u || debugView == 7u || debugView == 8u)
        displacement = reflectionMotion[coord];
    if (enhanced && !exported)
    {
        float4 motion = 0.0;
        [branch] if (miss && guide.z == -1.0 && guide.w < ReflectionMotionRange && (flags & FlagHistoryValid))
            motion = SkyReflectionMotion(coord, guide.w);
        reflectionMotion[coord] = motion;
    }
    if (debugView == 7u || debugView == 8u)
    {
        outputReflection[coord] = float4(displacement.w < 0.0 ? 0.0 : displacement.xyz, depthC);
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
    if (miss)
    {
        // Negative depth preserves the host sky. RGB can add a transient
        // glow, but never a reprojected surface from a previous frame.
        const float3 glow = guide.z == SkyGlow ? clamp(centre.rgb,0.0,8.0) : 0.0;
        outputReflection[coord] = float4(glow,-depthC);
        return;
    }

    const float spread = 0.5 + 0.75 * guide.w;
    const float tolerance = max(0.08, 0.02 * depthC);
    float3 sum = centre.rgb;
    float weight = 1.0;

    [branch]
    if (!movingHit && guide.w >= SpatialRoughness)
    {
        const float3 normal = FilterNormal(guide.xy,centreIndex);
        bool smallKernel = false;
        if ((flags & FlagFilter) && (flags & FlagHistoryValid) && centre.a > 0.96)
        {
            const float4 old = previousReflectionColor[coord];
            const float4 oldGeo = previousReflectionGeometry[coord];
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
        const float minRange = (qualityFlags & DisableCloseReflection) ? 0.35 : 0.09;
        const float inverseRange = rcp(max(minRange, guide.z * (0.1 + guide.w)));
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
                if (smallKernel && abs(x) > 1) continue;
                const int k = centreIndex + y * 12 + x;
                const float4 value = tileColor[k];
                const float depthT = tileDepthNormalZ[k].x;
                if (value.a <= 0.08 || depthT <= 0.0 || abs(depthT - depthC) > tolerance) continue;
                const float4 other = tileGuide[k];
                // Only static taps survive here. Their roughness is already untagged.
                if (other.w < 0.0 || (other.z > 0.0) != (guide.z > 0.0)) continue;
                if (abs(other.w - guide.w) > SpatialRoughnessTolerance || dot(normal, FilterNormal(other.xy,k)) < 0.9) continue;
                const float range = (other.z - guide.z) * inverseRange;
                const float w = gauss[abs(x)] * gauss[abs(y)] * value.a / (1.0+range*range);
                sum += value.rgb * w;
                weight += w;
            }
        }
    }
    // Preserve thin geometry when very few neighbours match the centre tap.
    const float neighbourTrust = saturate((weight - 1.0) * 2.0);
    const float3 filtered = lerp(centre.rgb, sum / weight, neighbourTrust);
    // Bound each sample before the game reprojects it. Ordinary surfaces
    // retain the SSR ceiling. Native stop lamps can exceed 20 in this buffer.
    const float ceiling = overlay && displacement.w == 0.0 ? clamp(displacement.y, 8.0, 32.0) : 8.0;
    float3 sharp = 0.0;
    [branch] if (guide.z > 0.0) sharp = SharpRadiance(coord, guide.w);
    outputReflection[coord] = float4(min(filtered + sharp, ceiling), depthC);
}
