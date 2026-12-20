// Inputs are active top-left rectangles. Motion is previous minus current UV without jitter.
cbuffer Sizes : register(b0)
{
    uint2 renderSize;
    uint2 displaySize;
    uint features;
    uint padding;
    float2 jitterDelta;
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

// One 8x8 group shares the 3x3 neighbourhoods, including a clamped border.
groupshared float tileDepth[100];
groupshared float tileTransparency[100];

[numthreads(8,8,1)]
void PrepareInputs(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex)
{
    const int2 last = int2(renderSize) - 1;
    const int2 origin = int2(id.xy & ~7u) - 1;
    const bool masks = (features & 8u) != 0;
    const bool gatherAlpha = masks && (features & 1u);
    for (uint j = lane; j < 100u; j += 64u)
    {
        const int2 tap = clamp(origin + int2(j % 10u,j / 10u), int2(0,0), last);
        tileDepth[j] = depth[tap];
        if (gatherAlpha) tileTransparency[j] = transparency[tap];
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
    else if (features & 1u) alpha = transparency[p];
    float coverage = alpha;
    const float tolerance = max(1e-6, (1.0 - z) * 0.04);
    int nearCount = 0;
    int farCount = 0;
    [unroll]
    for (int i = 0; i < 9; ++i)
    {
        if (i == 4) continue;
        const int2 offset = int2(i % 3, i / 3) - 1;
        const int2 q = clamp(p + offset, int2(0,0), last);
        const int index = centre + offset.x + 10 * offset.y;
        const float candidate = tileDepth[index];
        if (candidate > 0.0 && candidate < z - tolerance) ++nearCount;
        if (candidate > z + tolerance) ++farCount;
        if (candidate > 0.0 && candidate < closest)
        {
            source = q;
            closest = candidate;
        }
        if (gatherAlpha) coverage = max(coverage, 0.5 * tileTransparency[index]);
    }
    const float2 receiver = velocity[p];
    float2 mv = receiver;
    // Dilate only at a depth edge with distinct foreground movement.
    const float2 foreground = velocity[source];
    const float separation = length((mv - foreground) * float2(renderSize));
    // Keep a wire's own motion even where a second silhouette crosses it.
    const bool thin = farCount >= 5;
    if (nearCount >= 2 && !thin && separation > 0.5 && all(isfinite(foreground)))
        mv = foreground;
    const float3 rgb = masks ? max(scene[p].rgb, 0.0) : 0.0;
    float reactive = alpha;
    if (nearCount > 0 && isfinite(separation))
        reactive = max(reactive, (thin ? 0.18 : 0.45) * smoothstep(0.5, 5.0, separation));
    if (features & 2u)
    {
        // Compare the signed lighting contribution on the same receiver.
        // Store 1-z so half precision retains detail near the far plane.
        const float3 luma = float3(0.2126, 0.7152, 0.0722);
        const float delta = dot(max(litScene[p].rgb, 0.0) - rgb, luma) / (0.12 + dot(rgb, luma));
        const float light = isfinite(delta) ? clamp(delta, -1.0, 4.0) : 0.0;
        currentLighting[p] = float2(light, 1.0 - z);
        const float2 old = float2(p) + 0.5 + receiver * float2(renderSize) + jitterDelta;
        if ((features & 16u) && all(isfinite(old)) && all(old >= 0.0) && all(old < float2(renderSize)))
        {
            const float2 prior = previousLighting[int2(old)];
            const float confidence = 1.0 - smoothstep(tolerance, 2.0 * tolerance, abs(prior.y - (1.0 - z)));
            const float change = abs(light - prior.x) / (1.0 + max(abs(light), abs(prior.x)));
            reactive = max(reactive, confidence * 0.75 * smoothstep(0.04, 0.5, change));
        }
    }
    if (features & 4u)
    {
        const float4 hit = reflection[p];
        const float4 spec = material[p];
        const float gloss = saturate(min(spec.r, spec.b) * spec.g * 2.0);
        const float weight = hit.w * gloss;
        const float disagreement = saturate(length((hit.xy - mv) * float2(renderSize)) / 6.0);
        reactive = max(reactive, weight * disagreement);
        coverage = max(coverage, weight * 0.5);
        // Keep the receiver's vector dominant on mixed materials.
        if (source.x == p.x && source.y == p.y && alpha < 0.1)
            mv = lerp(mv, hit.xy, 0.35 * weight);
    }
    motionOut[p] = all(isfinite(mv)) ? clamp(mv, -1.0, 1.0) : 0.0;
    if (masks)
    {
        if (features & 1u)
            reactive = max(reactive, saturate(Peak(rgb) - 1.0) * max(alpha, coverage * 0.5));
        reactiveOut[p] = saturate(reactive);
        compositionOut[p] = saturate(coverage);
    }
}

// Preserve the scene for queued copies when an SDK fails or native DXR has no lighting output.
[numthreads(8,8,1)]
void SpatialFallback(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= displaySize)) return;
    if (all(renderSize == displaySize))
    {
        colorOut[id.xy] = scene[id.xy];
        return;
    }
    const float2 pos = (float2(id.xy) + 0.5) * float2(renderSize) / float2(displaySize) - 0.5;
    const int2 last = int2(renderSize) - 1;
    const int2 lo = int2(floor(pos));
    const int2 a = max(lo, int2(0,0)), b = min(lo + 1, last);
    const float2 f = frac(pos);
    colorOut[id.xy] = lerp(lerp(scene[a], scene[int2(b.x,a.y)], f.x),
                           lerp(scene[int2(a.x,b.y)], scene[b], f.x), f.y);
}
