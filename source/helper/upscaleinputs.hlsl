// Inputs are active top-left rectangles. Motion is previous minus current UV without jitter.
#include "upscaleinputflags.hlsli"

cbuffer Sizes : register(b0)
{
    uint2 renderSize;
    uint2 displaySize;
    uint features;
    uint padding;
    float2 sampleOffset; // pixel centre minus current raster offset
    float2 previousRasterOffset;
    float2 previousScale;
    uint2 previousSize;
    float2 inverseDepth; // reciprocal range and far plane
    row_major float3x4 previousXYW; // input is pixel XY, reciprocal view depth, 1
    MotionWindow motionWindow;
    float4 casterCentre;
    float4 casterDisplacement;
};
Texture2D<float4> scene : register(t0);
Texture2D<float> depth : register(t1);
Texture2D<float2> velocity : register(t2);
Texture2D<float> transparency : register(t3);
Texture2D<float4> litScene : register(t4);
Texture2D<float4> reflection : register(t5);
Texture2D<float4> material : register(t6);
Texture2D<float2> previousLighting : register(t7);
Texture2D<float2> preparedLighting : register(t8);
RWTexture2D<float2> motionOut : register(u0);
RWTexture2D<float> reactiveOut : register(u1);
RWTexture2D<float> compositionOut : register(u2);
RWTexture2D<float4> colorOut : register(u3);
RWTexture2D<float2> currentLighting : register(u4);

float Peak(float3 c) { return max(c.x, max(c.y, c.z)); }

float InputAlpha(int2 p)
{
    float value = transparency[p];
    return isfinite(value) ? saturate(value) : 1.0;
}

float LightingDelta(int2 p, float3 rgb)
{
    const float3 luma = float3(0.2126, 0.7152, 0.0722);
    const float3 base = max(scene[p].rgb, 0.0);
    const float delta = dot(rgb - base, luma) / (0.12 + dot(base, luma));
    return isfinite(delta) ? clamp(delta, -1.0, 4.0) : 0.0;
}

// Bound the search in view space. Perspective division cancels when
// both the distance and the search radius are scaled by inverse depth.
bool NearCaster(int2 p, float invZ)
{
    const float2 origin = float2(renderSize)*0.5;
    const float2 xy = float2(p)+sampleOffset-origin - (casterCentre.xy-origin)*(casterCentre.z*invZ);
    const float3 d = float3(xy,(1.0-casterCentre.z*invZ)*casterDisplacement.w);
    const float radius = casterCentre.w*casterDisplacement.w*invZ;
    return dot(d,d) <= radius*radius;
}

float EncodeCaster(float3 rgb, float delta)
{
    const float y = dot(rgb,float3(0.2126,0.7152,0.0722));
    return isfinite(y) ? f16tof32(PackCasterLight(delta,saturate(y/(0.18+y)))) : delta;
}

float ReadShadowLight(int2 p, float invZ)
{
    const bool caster = (features & InputCaster) && NearCaster(p,invZ);
    [branch] if (features & InputLighting)
    {
        const float3 rgb = max(litScene[p].rgb,0.0);
        const float delta = LightingDelta(p,rgb);
        return caster ? EncodeCaster(rgb,delta) : delta;
    }
    [branch] if (caster) return EncodeCaster(max(scene[p].rgb,0.0),0.0);
    return 0.0;
}

float2 StoreShadowLighting(int2 p, float z)
{
    // Only surfaces can contribute to a shadow match, even in a later frame.
    float2 now = float2(0.0, LightingInverseDepth(z,inverseDepth.x,inverseDepth.y));
    [branch] if (now.y > 0.0)
        now.x = ReadShadowLight(p,now.y);
    currentLighting[p] = now;
    return now;
}

// One 8x8 group shares the 3x3 neighbourhoods, with zero outside the active rectangle.
groupshared float tileDepth[100];
groupshared float tileTransparency[100];

[numthreads(8,8,1)]
void PrepareInputs(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex)
{
    const int2 last = int2(renderSize) - 1;
    const int2 origin = int2(id.xy & ~7u) - 1;
    const bool masks = (features & OutputMasks) != 0;
    const bool reflected = (features & InputReflection) != 0;
    const bool gatherAlpha = masks && (features & InputTransparency);
    for (uint j = lane; j < 100u; j += 64u)
    {
        // Count each neighbour once. Clamping can turn a single foreground
        // sample on the border into two votes for dilating its motion.
        const int2 tap = origin + int2(j % 10u,j / 10u);
        const bool inside = all(tap >= 0) && all(tap <= last);
        tileDepth[j] = inside ? depth[tap] : 0.0;
        if (gatherAlpha) tileTransparency[j] = inside ? InputAlpha(tap) : 0.0;
    }
    GroupMemoryBarrierWithGroupSync();
    if (any(id.xy >= renderSize)) return;
    const int2 p = int2(id.xy);
    const int centre = int(lane / 8u) * 10 + int(lane % 8u) + 11;
    const float z = tileDepth[centre];
    ForegroundDepths layers = {z,z};
    int2 source = p;
    float alpha = 0.0;
    if (gatherAlpha) alpha = tileTransparency[centre];
    float neighbourAlpha = 0.0;
    const float tolerance = InputDepthTolerance(z);
    uint farCount = 0u;
    [unroll]
    for (int i = 0; i < 8; ++i)
    {
        const int2 offset = ForegroundOffsets[i];
        const int index = centre + offset.x + 10 * offset.y;
        const float candidate = tileDepth[index];
        const float donorDepth = InputDonorDepth(candidate,z);
        if (donorDepth < layers.closest) source = p + offset;
        layers = AddForegroundDepth(layers,donorDepth);
        if (candidate > z + tolerance) ++farCount;
        if (gatherAlpha) neighbourAlpha = max(neighbourAlpha, tileTransparency[index]);
    }
    // InputAlpha clamps every tap. Apply the common weight once.
    float coverage = max(alpha, 0.5 * neighbourAlpha);
    const float2 receiver = velocity[p];
    // Keep an off-screen vector for disocclusion, but never mix it with
    // reflection motion or spread it to adjacent background pixels.
    const bool validMotion = MotionWithinViewport(receiver.x, receiver.y);
    const float2 centrePx = float2(p) + sampleOffset;
    const float2 previousPx = centrePx + receiver * float2(renderSize);
    const bool receiverInside = validMotion && MotionVisible(previousPx.x, previousPx.y, motionWindow);
    const bool finiteMotion = all(isfinite(receiver));
    float2 mv = finiteMotion ? receiver : 0.0;
    float reactive = validMotion ? alpha : 1.0;
    // Keep a wire's own motion even where a second silhouette crosses it.
    const bool thin = ThinForeground(farCount,id.x,id.y,renderSize.x,renderSize.y);
    const bool hasForeground = InputForeground(layers.closest,z,tolerance);
    const bool dilate = AllowMotionDilation(features,thin,receiverInside,finiteMotion) && ForegroundSupported(layers,z);
    const float edgeLimit = ForegroundMaskLimit(thin);
    const bool maskEdge = masks && hasForeground && reactive < edgeLimit;
    [branch] if (dilate || maskEdge)
    {
        const float2 foreground = velocity[source];
        if (MotionWithinViewport(foreground.x, foreground.y))
        {
            const float2 offset = (mv - foreground) * float2(renderSize);
            const float distanceSq = dot(offset, offset);
            if (dilate && (distanceSq > 0.25 || !validMotion))
            {
                // Both the sampled neighbour and the pixel borrowing its
                // motion must have been visible before the camera moved.
                const float2 borrowed = centrePx + foreground * float2(renderSize);
                const int2 donor = source - p;
                if (InputBorrowInside(borrowed.x, borrowed.y, donor.x, donor.y, motionWindow))
                    mv = foreground;
            }
            if (maskEdge)
                reactive = max(reactive, edgeLimit * smoothstep(0.5, 5.0, sqrt(distanceSq)));
        }
    }
    // Mask generation already has the centre alpha. Motion alone only
    // needs transparency for eligible pixels with a usable reflected hit.
    float4 hit = 0.0;
    const bool needMasks = masks && ReflectionCanRaiseMasks(1.0, reactive, coverage, true);
    const bool silhouette = ReflectionSilhouette(features,thin,farCount);
    bool mixReflection = AllowReflectionMotion(hasForeground, silhouette, alpha, receiverInside);
    [branch] if (reflected && (needMasks || mixReflection))
        hit = reflection[p];
    const bool validHit = hit.w > 0.0 && all(isfinite(hit));
    // Equal vectors need no blending or disagreement mask. Keep coverage
    // for composition and HDR highlights, even on a static shot.
    const bool differentMotion = any(hit.xy != mv);
    mixReflection = mixReflection && differentMotion;
    // FP16 storage can round an otherwise valid reflected vector past
    // the edge. Keep its mask response but never steer motion off screen.
    [branch] if (validHit && mixReflection)
    {
        const float2 oldHit = centrePx + hit.xy * float2(renderSize);
        mixReflection = MotionWithinViewport(hit.x, hit.y) && MotionVisible(oldHit.x, oldHit.y, motionWindow);
        [branch] if (mixReflection && !masks && (features & InputTransparency))
            mixReflection = AllowReflectionMotion(hasForeground, silhouette, InputAlpha(p), receiverInside);
    }
    const float hitConfidence = saturate(hit.w);
    const bool maskReflection = masks && ReflectionCanRaiseMasks(hitConfidence, reactive, coverage, differentMotion);
    [branch] if (validHit && (maskReflection || mixReflection))
    {
        const float4 spec = material[p];
        const float gloss = ReflectionMotionGloss(spec.g, hitConfidence);
        const float weight = hitConfidence * saturate(min(spec.r, spec.b) * gloss * 2.0);
        if (maskReflection)
        {
            const float disagreement = saturate(length((hit.xy - mv) * float2(renderSize)) / 6.0);
            reactive = max(reactive, weight * disagreement);
            coverage = max(coverage, weight * 0.5);
        }
        // Keep the receiver's vector dominant on mixed materials.
        if (mixReflection)
            mv = lerp(mv, hit.xy, 0.35 * weight);
    }
    const bool storeLighting = (features & OutputLighting) != 0;
    motionOut[p] = all(isfinite(mv)) ? clamp(mv, -1.0, 1.0) : 0.0;
    [branch] if (!masks)
    {
        // Only the later interpolation pass needs the previous field.
        if (storeLighting) StoreShadowLighting(p,z);
        return;
    }
    const float highlight = InputHighlightWeight(gatherAlpha, coverage, reactive);
    // Measure peaks in the same colour that FSR receives. Reuse that
    // sample for the signed delta when we have lighting history storage.
    float3 rgb = 0.0;
    const float invZ = LightingInverseDepth(z,inverseDepth.x,inverseDepth.y);
    const bool caster = (features & InputCaster) && invZ > 0.0 && NearCaster(p,invZ);
    [branch] if ((storeLighting && (features & InputLighting)) || caster || highlight > 0.0)
    {
        [branch] if (features & InputLighting) rgb = max(litScene[p].rgb, 0.0);
        else rgb = max(scene[p].rgb, 0.0);
    }
    // Both masks take a maximum. An HDR highlight can already dominate
    // the lighting change, in which case there is no depth test to do.
    reactive = max(reactive, saturate(Peak(rgb) - 1.0) * highlight);
    if (storeLighting)
    {
        // Compare the signed lighting contribution on the same receiver.
        // Reciprocal metres keep half precision independent of clip planes.
        const float light = (features & InputLighting) ? LightingDelta(p,rgb) : 0.0;
        currentLighting[p] = float2(caster ? EncodeCaster(rgb,light) : light,invZ);
        const float2 old = float2(LightingHistoryPixel(previousPx.x, previousScale.x, previousRasterOffset.x),
                                  LightingHistoryPixel(previousPx.y, previousScale.y, previousRasterOffset.y));
        [branch] if ((features & InputLightingHistory) && (features & InputLighting) && invZ >= 0.0 && receiverInside && reactive < LightingMaskLimit &&
            InsideRaster(old.x, old.y, previousSize.x, previousSize.y))
        {
            const float2 prior = previousLighting[int2(old)];
            const float priorLight = prior.x <= -2.0 ? UnpackLightingDelta(f32tof16(prior.x)) : prior.x;
            const float change = abs(light - priorLight) / (1.0 + max(abs(light), abs(priorLight)));
            const float weight = LightingMaskLimit * smoothstep(0.04, 0.5, change);
            [branch] if (weight > reactive)
            {
                const float3 camera = mul(previousXYW,float4(centrePx,invZ,1.0));
                const float2 drift = camera.xy - camera.z * previousPx;
                const float limit = tolerance * inverseDepth.x;
                const float error = LightingDepthError(invZ,prior.y,camera.z,drift.x,drift.y,limit);
                const float confidence = 1.0 - smoothstep(limit, 2.0 * limit, error);
                reactive = max(reactive, confidence * weight);
            }
        }
    }
    reactiveOut[p] = saturate(reactive);
    compositionOut[p] = saturate(coverage);
}

static const float ShadowMinInverseDepth = 1.0 / 32.0;

// The dedicated pass cannot read the neighbour's in-flight lighting UAV.
// Reject silhouettes before loading either HDR colour in that variant.
bool ShadowNeighbour(int2 tap, float inverseZ, float limit, out float2 field)
{
    field = 0.0;
    if (any(uint2(tap) >= renderSize)) return false;
#ifdef STORE_SHADOW_INPUTS
    const float z = LightingInverseDepth(depth[tap],inverseDepth.x,inverseDepth.y);
    [branch] if (!(abs(z - inverseZ) <= limit)) return false;
    field = float2(ReadShadowLight(tap,z),z);
#else
    field = preparedLighting[tap];
    if (!(abs(field.y - inverseZ) <= limit)) return false;
#endif
    return true;
}

// At the contact patch a moving tyre may pass the road's depth test.
// Validate the vector at the donor's own depth and projected position.
bool ShadowRoadTap(int2 tap, float inverseZ)
{
    const float2 donor = velocity[tap];
    const float2 centre = float2(tap) + sampleOffset;
    const float2 old = centre + donor * float2(renderSize);
    const float3 clip = mul(previousXYW,float4(centre,inverseZ,1.0));
    if (!MotionWithinViewport(donor.x,donor.y) || !MotionVisible(old.x,old.y,motionWindow) ||
        !StaticShadowReceiver(old.x,old.y,clip.x,clip.y,clip.z)) return false;
    [branch] if (features & InputTransparency)
        if (InputAlpha(tap) >= 0.1) return false;
    return true;
}

float2 ShadowVelocity(int2 p, float2 now, float2 mv)
{
    const bool caster = now.x <= -2.0;
    if (!(features & (caster ? InputCasterHistory : InputSunMotion))) return mv;
    const float2 centre = float2(p) + sampleOffset;
    const float2 old = centre + mv * float2(renderSize);
    if (!MotionWithinViewport(mv.x,mv.y) || !MotionVisible(old.x,old.y,motionWindow)) return mv;
    const float2 oldRaster = old * previousScale + previousRasterOffset;
    if (!InsideRaster(oldRaster.x,oldRaster.y,previousSize.x,previousSize.y)) return mv;
    const float2 prior = previousLighting[int2(oldRaster)];
    if (!(prior.y > 0.0) || caster != (prior.x <= -2.0)) return mv;
    float currentLight = now.x, oldLight = prior.x;
    [branch] if (caster)
    {
        currentLight = CasterBrightness(f32tof16(now.x));
        oldLight = CasterBrightness(f32tof16(prior.x));
        if (abs(currentLight-oldLight) <= 0.075) return mv;
    }
    else if (min(now.x,prior.x) >= -0.06 ||
        abs(now.x - prior.x) <= ShadowMinEvidence) return mv;

    // Reject disocclusions and motion inconsistent with a static receiver.
    // Project the direction once. The receiver adds the translation
    // column scaled by its reciprocal view depth.
    const float3 ray = mul(previousXYW,float4(centre,0.0,1.0));
    const float3 translation = float3(previousXYW[0].z,previousXYW[1].z,previousXYW[2].z);
    const float3 camera = ray + translation * now.y;
    const float limit = 0.04 * now.y;
    if (!StaticShadowReceiver(old.x,old.y,camera.x,camera.y,camera.z) ||
        !(abs(prior.y * camera.z - now.y) <= limit)) return mv;

    // Translate the receiver by the actual previous-minus-current caster
    // displacement. Outside that volume keep the chase-camera hypothesis.
    const float3 follow = caster ? camera + casterDisplacement.xyz*now.y : ray;
    if (!(follow.z > 0.0)) return mv;
    const float2 tracked = follow.xy / follow.z;
    const float2 shift = old - tracked;
    const float pixelsSq = dot(shift,shift);
    if (!(pixelsSq >= 2.25 && pixelsSq < ShadowMaxRadiusSq) || !MotionVisible(tracked.x,tracked.y,motionWindow)) return mv;
    const float2 trackRaster = tracked * previousScale + previousRasterOffset;
    [branch] if (!InsideRaster(trackRaster.x,trackRaster.y,previousSize.x,previousSize.y)) return mv;

    // First confirm the moving edge in lighting history. Ordinary
    // shading changes need no host motion or transparency lookup.
    const float2 match = previousLighting[int2(trackRaster)];
    [branch] if (!(abs(match.y * follow.z - now.y) <= limit) || caster != (match.x <= -2.0)) return mv;
    const float matchLight = caster ? CasterBrightness(f32tof16(match.x)) : match.x;
    if (!ShadowMatchPossible(currentLight,oldLight,matchLight)) return mv;
#ifndef STORE_SHADOW_INPUTS
    // Keep reflected motion and repaired inputs intact.
    [branch] if (any(velocity[p] != mv)) return mv;
#endif
    [branch] if (features & InputTransparency)
        if (InputAlpha(p) >= 0.1) return mv;
    [branch] if (caster)
    {
        // Check the opposite end at the translated road position. A line
        // painted on the road follows the receiver and fails this pairing.
        const ShadowEndpoint sweep = ProjectShadowEndpoint(previousXYW,old.x,old.y,shift.x,shift.y,follow.z,camera.z);
        const int2 other = p + int2(round(float2(sweep.dx,sweep.dy)));
        if (!(sweep.depthRatio > 0.0) || all(other == p)) return mv;
        float2 side;
        if (!ShadowNeighbour(other,now.y*sweep.depthRatio,limit*sweep.depthRatio,side) || !(side.x <= -2.0)) return mv;
        const float weight = CasterEdgeWeight(currentLight,CasterBrightness(f32tof16(side.x)),oldLight,matchLight);
        if (!(weight > 0.0) || !ShadowRoadTap(other,side.y)) return mv;
        return mv - shift * weight / float2(renderSize);
    }
    const int2 tap = p + int2(round(shift * min(1.0,3.0 * rsqrt(pixelsSq))));
    float2 neighbour;
    if (!ShadowNeighbour(tap,now.y,limit,neighbour) || neighbour.x <= -2.0) return mv;
    float weight = ShadowEdgeWeight(now.x,neighbour.x,prior.x,match.x,pixelsSq);
    weight *= ShadowSweepWeight(pixelsSq,now.x,neighbour.x,prior.x,match.x);
    const bool search = weight < 1.0 && SearchShadowEndpoint(pixelsSq,now.x,neighbour.x,prior.x,match.x);
    if (!(weight > 0.0 || search)) return mv;
    [branch] if (!ShadowRoadTap(tap,neighbour.y)) return mv;
    [branch] if (search)
    {
        // A missing or occluded endpoint must not discard a valid short match.
        const ShadowEndpoint projected = ProjectShadowEndpoint(previousXYW,old.x,old.y,shift.x,shift.y,ray.z,camera.z);
        const float2 offset = round(float2(projected.dx,projected.dy));
        const int2 endpoint = p + int2(offset);
        const float reachSq = max(pixelsSq,dot(offset,offset));
        [branch] if (projected.depthRatio > 0.0 && reachSq < ShadowMaxRadiusSq && any(endpoint != tap) && any(endpoint != p))
        {
            float2 farSide;
            const bool valid = ShadowNeighbour(endpoint,now.y * projected.depthRatio,limit * projected.depthRatio,farSide);
            [branch] if (valid && ShadowMismatch(farSide.x,prior.x) < ShadowMinEvidence)
            {
                [branch] if (ShadowRoadTap(endpoint,farSide.y))
                    weight = max(weight,ShadowEdgeWeight(now.x,farSide.x,prior.x,match.x,pixelsSq) *
                        ShadowSweepWeight(reachSq,now.x,farSide.x,prior.x,match.x));
            }
        }
    }
    return mv - shift * weight / float2(renderSize);
}

// The upscaler has already consumed the original surface vectors.
[numthreads(8,8,1)]
void ShadowMotion(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= renderSize)) return;
    const int2 p = int2(id.xy);
#ifdef STORE_SHADOW_INPUTS
    const float z = depth[p];
    const float2 now = StoreShadowLighting(p,z);
    [branch] if (!WritesPreparedMotion(true,features)) return;
    const float2 mv = velocity[p];
    float2 corrected = mv;
    [branch] if (now.y > ShadowMinInverseDepth)
        corrected = ShadowVelocity(p,now,mv);
    motionOut[p] = all(isfinite(corrected)) ? clamp(corrected,-1.0,1.0) : 0.0;
#else
    const float2 now = preparedLighting[p];
    // The upscaler already left a valid vector here. Avoid a typed UAV
    // load for distant receivers and sky when no correction is possible.
    [branch] if (!(now.y > ShadowMinInverseDepth)) return;
    const float2 mv = motionOut[p];
    const float2 corrected = ShadowVelocity(p,now,mv);
    if (any(corrected != mv)) motionOut[p] = corrected;
#endif
}

// Only a failed SDK frame with different render and display sizes needs scaling.
[numthreads(8,8,1)]
void SpatialFallback(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= displaySize)) return;
    const float2 pos = (float2(id.xy) + 0.5) * float2(renderSize) / float2(displaySize) - 0.5;
    const int2 last = int2(renderSize) - 1;
    const int2 lo = int2(floor(pos));
    const int2 a = max(lo, int2(0,0)), b = min(lo + 1, last);
    const float2 f = frac(pos);
    colorOut[id.xy] = lerp(lerp(scene[a], scene[int2(b.x,a.y)], f.x),
                           lerp(scene[int2(a.x,b.y)], scene[b], f.x), f.y);
}
