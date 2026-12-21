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
    row_major float3x4 previousXYW;
    MotionWindow motionWindow;
};
Texture2D<float4> scene : register(t0);
Texture2D<float> depth : register(t1);
Texture2D<float2> velocity : register(t2);
Texture2D<float> transparency : register(t3);
Texture2D<float4> litScene : register(t4);
Texture2D<float4> reflection : register(t5);
Texture2D<float4> material : register(t6);
Texture2D<float2> previousLighting : register(t7);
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
    float closest = z;
    int2 source = p;
    float alpha = 0.0;
    if (gatherAlpha) alpha = tileTransparency[centre];
    float neighbourAlpha = 0.0;
    const float tolerance = InputDepthTolerance(z);
    int nearCount = 0;
    uint farCount = 0u;
    [unroll]
    for (int i = 0; i < 9; ++i)
    {
        if (i == 4) continue;
        const int2 offset = int2(i % 3, i / 3) - 1;
        const int index = centre + offset.x + 10 * offset.y;
        const float candidate = tileDepth[index];
        if (InputForeground(candidate,z,tolerance))
        {
            ++nearCount;
            if (candidate < closest)
            {
                source = p + offset;
                closest = candidate;
            }
        }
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
    const bool dilate = nearCount >= 2 && !thin && (receiverInside || !finiteMotion);
    const float edgeLimit = ForegroundMaskLimit(thin);
    const bool maskEdge = masks && nearCount > 0 && reactive < edgeLimit;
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
    const bool needMasks = masks && ReflectionCanRaiseMasks(1.0, reactive, coverage);
    bool mixReflection = AllowReflectionMotion(nearCount, thin, alpha, receiverInside);
    [branch] if (reflected && (needMasks || mixReflection))
        hit = reflection[p];
    const bool validHit = hit.w > 0.0 && all(isfinite(hit));
    // FP16 storage can round an otherwise valid reflected vector past
    // the edge. Keep its mask response but never steer motion off screen.
    [branch] if (validHit && mixReflection)
    {
        const float2 oldHit = centrePx + hit.xy * float2(renderSize);
        mixReflection = MotionWithinViewport(hit.x, hit.y) && MotionVisible(oldHit.x, oldHit.y, motionWindow);
        [branch] if (mixReflection && !masks && (features & InputTransparency))
            mixReflection = AllowReflectionMotion(nearCount, thin, InputAlpha(p), receiverInside);
    }
    const float hitConfidence = saturate(hit.w);
    const bool maskReflection = masks && ReflectionCanRaiseMasks(hitConfidence, reactive, coverage);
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
    const float highlight = InputHighlightWeight(gatherAlpha, coverage, reactive);
    // Measure peaks in the same colour that FSR receives. Reuse that
    // sample for the signed delta when we have lighting history storage.
    float3 rgb = 0.0;
    [branch] if (storeLighting || highlight > 0.0)
    {
        [branch] if (features & InputLighting) rgb = max(litScene[p].rgb, 0.0);
        else rgb = max(scene[p].rgb, 0.0);
    }
    if (storeLighting)
    {
        // Compare the signed lighting contribution on the same receiver.
        // Reciprocal metres keep half precision independent of clip planes.
        const float3 luma = float3(0.2126, 0.7152, 0.0722);
        const float3 base = max(scene[p].rgb, 0.0);
        const float delta = dot(rgb - base, luma) / (0.12 + dot(base, luma));
        const float light = isfinite(delta) ? clamp(delta, -1.0, 4.0) : 0.0;
        const float invZ = z < 1.0 ? (1.0-z)*inverseDepth.x + inverseDepth.y : 0.0;
        currentLighting[p] = float2(light, invZ);
        const float2 old = float2(LightingHistoryPixel(previousPx.x, previousScale.x, previousRasterOffset.x),
                                  LightingHistoryPixel(previousPx.y, previousScale.y, previousRasterOffset.y));
        [branch] if ((features & InputLightingHistory) && receiverInside && reactive < LightingMaskLimit &&
            InsideRaster(old.x, old.y, previousSize.x, previousSize.y))
        {
            const float2 prior = previousLighting[int2(old)];
            const float change = abs(light - prior.x) / (1.0 + max(abs(light), abs(prior.x)));
            const float weight = LightingMaskLimit * smoothstep(0.04, 0.5, change);
            [branch] if (weight > reactive)
            {
                const float3 camera = mul(previousXYW,float4(centrePx,1.0-z,1.0));
                const float2 drift = camera.xy - camera.z * previousPx;
                const float limit = tolerance * inverseDepth.x;
                const float error = LightingDepthError(invZ,prior.y,camera.z,drift.x,drift.y,limit);
                const float confidence = 1.0 - smoothstep(limit, 2.0 * limit, error);
                reactive = max(reactive, confidence * weight);
            }
        }
    }
    motionOut[p] = all(isfinite(mv)) ? clamp(mv, -1.0, 1.0) : 0.0;
    if (masks)
    {
        reactive = max(reactive, saturate(Peak(rgb) - 1.0) * highlight);
        reactiveOut[p] = saturate(reactive);
        compositionOut[p] = saturate(coverage);
    }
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
