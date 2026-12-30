cbuffer Constants : register(b0)
{
    uint outWidth;
    uint outHeight;
    uint nrWidth;
    uint nrHeight;
    uint guideWidth;
    uint guideHeight;
    uint reset;
    float haloGuard;
    float mvScaleX;
    float mvScaleY;
};

Texture2D<float4> src : register(t0);
Texture2D<float4> baseTex : register(t1);
Texture2D<float> depthTex : register(t2);
Texture2D<float2> motionTex : register(t3);

RWTexture2D<float4> dst : register(u0);
RWTexture2D<float4> dstBase : register(u1);
RWStructuredBuffer<float> exposureBuf : register(u2);
RWTexture2D<float> dstDepth : register(u3);
RWTexture2D<float2> dstMotion : register(u4);

SamplerState linClamp : register(s0);

float3 LinearToSrgb(float3 c)
{
    float3 lo = c * 12.92;
    float3 hi = 1.055 * pow(max(c, 0.0), 1.0 / 2.4) - 0.055;
    return lerp(lo, hi, step(0.0031308, c));
}

float3 SrgbToLinear(float3 c)
{
    float3 lo = c / 12.92;
    float3 hi = pow(max((c + 0.055) / 1.055, 0.0), 2.4);
    return lerp(lo, hi, step(0.04045, c));
}

float3 SanitizeRgb(float3 c)
{
    return float3(
        isfinite(c.x) ? max(c.x, 0.0) : 0.0,
        isfinite(c.y) ? max(c.y, 0.0) : 0.0,
        isfinite(c.z) ? max(c.z, 0.0) : 0.0);
}

groupshared float sLogLuma[256];

// Estimates smoothed frame exposure from a 16x16 log-luminance grid so the
// neural network always sees a well-exposed mid-range image in dark interiors
// and bright daylight alike.
[numthreads(16, 16, 1)]
void NrProxyExposure(uint3 tid : SV_GroupThreadID, uint gi : SV_GroupIndex)
{
    uint2 p = uint2(((tid.x * 2u + 1u) * outWidth) / 32u, ((tid.y * 2u + 1u) * outHeight) / 32u);
    p = min(p, uint2(max(outWidth, 1u) - 1u, max(outHeight, 1u) - 1u));
    float3 c = src.Load(int3(p, 0)).rgb;
    float luma = dot(c, float3(0.2126, 0.7152, 0.0722));
    luma = isfinite(luma) ? clamp(luma, 1e-4, 64.0) : 0.18;
    sLogLuma[gi] = log2(luma);
    GroupMemoryBarrierWithGroupSync();

    [unroll]
    for (uint s = 128u; s > 0u; s >>= 1u)
    {
        if (gi < s) sLogLuma[gi] += sLogLuma[gi + s];
        GroupMemoryBarrierWithGroupSync();
    }

    if (gi == 0u)
    {
        float avgLuma = exp2(sLogLuma[0] / 256.0);
        float target = clamp(0.18 / max(avgLuma, 0.015), 0.25, 8.0);
        float prev = exposureBuf[0];
        exposureBuf[0] = (reset != 0u || !isfinite(prev) || prev <= 0.0) ? target : lerp(prev, target, 0.12);
    }
}

// Reversible hue-preserving (max-channel Reinhard) linear HDR -> display-referred
// sRGB proxy at nrWidth x nrHeight. Writes both dst (network input) and dstBase
// (unmodified encoded baseline for band-separated scaled decode).
[numthreads(8, 8, 1)]
void NrProxyEncode(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= nrWidth || id.y >= nrHeight) return;
    float3 c;
    if (nrWidth == outWidth && nrHeight == outHeight)
    {
        c = SanitizeRgb(src.Load(int3(id.xy, 0)).rgb);
    }
    else
    {
        float2 invNr = 1.0 / float2(nrWidth, nrHeight);
        float2 uv = (float2(id.xy) + 0.5) * invNr;
        float2 d = 0.25 * invNr;
        float3 s0 = SanitizeRgb(src.SampleLevel(linClamp, uv + float2(-d.x, -d.y), 0).rgb);
        float3 s1 = SanitizeRgb(src.SampleLevel(linClamp, uv + float2( d.x, -d.y), 0).rgb);
        float3 s2 = SanitizeRgb(src.SampleLevel(linClamp, uv + float2(-d.x,  d.y), 0).rgb);
        float3 s3 = SanitizeRgb(src.SampleLevel(linClamp, uv + float2( d.x,  d.y), 0).rgb);
        c = 0.25 * (s0 + s1 + s2 + s3);

        // Downsample depth and motion to nrWidth x nrHeight using closest-depth
        // selection so foreground silhouettes stay crisp for DLSSNR-AMD.
        if (guideWidth > 0u && guideHeight > 0u)
        {
            int2 maxG = int2(guideWidth - 1u, guideHeight - 1u);
            float2 gPos = uv * float2(guideWidth, guideHeight) - 0.5;
            int2 g0 = clamp(int2(floor(gPos)), int2(0, 0), maxG);
            int2 g1 = min(g0 + int2(1, 0), maxG);
            int2 g2 = min(g0 + int2(0, 1), maxG);
            int2 g3 = min(g0 + int2(1, 1), maxG);
            float d0 = depthTex.Load(int3(g0, 0));
            float d1 = depthTex.Load(int3(g1, 0));
            float d2 = depthTex.Load(int3(g2, 0));
            float d3 = depthTex.Load(int3(g3, 0));
            int2 bestG = g0;
            float bestD = d0;
            if (d1 < bestD) { bestD = d1; bestG = g1; }
            if (d2 < bestD) { bestD = d2; bestG = g2; }
            if (d3 < bestD) { bestD = d3; bestG = g3; }
            dstDepth[id.xy] = bestD;
            dstMotion[id.xy] = motionTex.Load(int3(bestG, 0));
        }
    }
    float exposure = clamp(exposureBuf[0], 0.05, 16.0);
    float3 scaled = c * exposure;
    float peak = max(scaled.r, max(scaled.g, scaled.b));
    float3 mapped = scaled / (1.0 + peak);
    float4 encoded = float4(LinearToSrgb(mapped), 1.0);
    dst[id.xy] = encoded;
    dstBase[id.xy] = encoded;
}

// Highlight-safe, band-separated inverse of NrProxyEncode with Silhouette Halo Guard:
// - When nrWidth < outWidth, transfers only the network's edit (nrMapped - baseMapped)
//   onto full-resolution origSafe, preserving 100% of native sharpness.
// - On moving object silhouettes (simultaneous depth + motion discontinuity), damps
//   the network's temporal delta to eliminate trailing halos behind vehicles and peds.
// - Caps the inverse-Reinhard Jacobian in bright highlights/sky to prevent noise amplification.
[numthreads(8, 8, 1)]
void NrProxyDecode(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= outWidth || id.y >= outHeight) return;
    float4 origPx = dst[id.xy];
    float3 origSafe = SanitizeRgb(origPx.rgb);
    float exposure = clamp(exposureBuf[0], 0.05, 16.0);
    float3 origScaled = origSafe * exposure;
    float origPeak = max(origScaled.r, max(origScaled.g, origScaled.b));
    float3 origMapped = origScaled / (1.0 + origPeak);

    const bool reproject = (reset & 2u) != 0u;
    float3 delta;
    if (!reproject && nrWidth == outWidth && nrHeight == outHeight)
    {
        float3 srgb = src.Load(int3(id.xy, 0)).rgb;
        srgb = float3(
            isfinite(srgb.x) ? saturate(srgb.x) : 0.0,
            isfinite(srgb.y) ? saturate(srgb.y) : 0.0,
            isfinite(srgb.z) ? saturate(srgb.z) : 0.0);
        delta = SrgbToLinear(srgb) - origMapped;
    }
    else
    {
        float2 uv = (float2(id.xy) + 0.5) / float2(outWidth, outHeight);
        float2 sampleUv = uv;
        float2 mUv = 0.0;
        if (reproject && guideWidth > 0u && guideHeight > 0u)
        {
            int2 maxG = int2(guideWidth - 1u, guideHeight - 1u);
            int2 gp = min(int2(uv * float2(guideWidth, guideHeight)), maxG);
            float2 m = motionTex.Load(int3(gp, 0)) * float2(mvScaleX, mvScaleY);
            mUv = m / float2(guideWidth, guideHeight);
            if (all(isfinite(mUv)))
                sampleUv = saturate(uv + mUv);
        }

        float3 nrSrgb = src.SampleLevel(linClamp, sampleUv, 0).rgb;
        float3 baseSrgb = baseTex.SampleLevel(linClamp, sampleUv, 0).rgb;
        nrSrgb = float3(
            isfinite(nrSrgb.x) ? saturate(nrSrgb.x) : 0.0,
            isfinite(nrSrgb.y) ? saturate(nrSrgb.y) : 0.0,
            isfinite(nrSrgb.z) ? saturate(nrSrgb.z) : 0.0);
        baseSrgb = float3(
            isfinite(baseSrgb.x) ? saturate(baseSrgb.x) : 0.0,
            isfinite(baseSrgb.y) ? saturate(baseSrgb.y) : 0.0,
            isfinite(baseSrgb.z) ? saturate(baseSrgb.z) : 0.0);
        float3 baseLin = SrgbToLinear(baseSrgb);
        delta = SrgbToLinear(nrSrgb) - baseLin;

        if (reproject)
        {
            // Compare in perceptually uniform sRGB so dark silhouettes over dark
            // asphalt (night/evening) are reliably detected as disocclusions.
            // When disoccluded, search nearby donors for a matching background pixel
            // so the NR tone transfers without copying the foreground silhouette.
            float3 origSrgb = LinearToSrgb(origMapped);
            float3 diff = abs(baseSrgb - origSrgb);
            float bestDiff = max(diff.r, max(diff.g, diff.b));
            if (bestDiff > 0.05)
            {
                float2 px = 1.0 / float2(outWidth, outHeight);
                float2 donorUvs[6] = {
                    saturate(sampleUv + float2( 20.0 * px.x, 0.0)),
                    saturate(sampleUv + float2(-20.0 * px.x, 0.0)),
                    saturate(sampleUv + float2( 48.0 * px.x, 0.0)),
                    saturate(sampleUv + float2(-48.0 * px.x, 0.0)),
                    saturate(sampleUv + float2(0.0,  32.0 * px.y)),
                    saturate(sampleUv + float2(0.0, -32.0 * px.y))
                };
                float3 bestDelta = delta;
                [unroll]
                for (uint i = 0u; i < 6u; ++i)
                {
                    float3 dBase = baseTex.SampleLevel(linClamp, donorUvs[i], 0).rgb;
                    dBase = float3(
                        isfinite(dBase.x) ? saturate(dBase.x) : 0.0,
                        isfinite(dBase.y) ? saturate(dBase.y) : 0.0,
                        isfinite(dBase.z) ? saturate(dBase.z) : 0.0);
                    float3 dd = abs(dBase - origSrgb);
                    float dMax = max(dd.r, max(dd.g, dd.b));
                    if (dMax < bestDiff)
                    {
                        bestDiff = dMax;
                        float3 dNr = src.SampleLevel(linClamp, donorUvs[i], 0).rgb;
                        dNr = float3(
                            isfinite(dNr.x) ? saturate(dNr.x) : 0.0,
                            isfinite(dNr.y) ? saturate(dNr.y) : 0.0,
                            isfinite(dNr.z) ? saturate(dNr.z) : 0.0);
                        bestDelta = SrgbToLinear(dNr) - SrgbToLinear(dBase);
                    }
                }
                delta = bestDelta;
                // If no matching background donor exists, fade delta cleanly to zero
                // so a foreground silhouette can never ghost onto the background.
                float conf = 1.0 - smoothstep(0.06, 0.16, bestDiff);
                delta *= conf;
            }
        }
    }

    if (haloGuard > 0.0 && guideWidth > 0u && guideHeight > 0u)
    {
        int2 maxG = int2(guideWidth - 1u, guideHeight - 1u);
        int2 gp = min(int2((float2(id.xy) + 0.5) * float2(guideWidth, guideHeight) / float2(outWidth, outHeight)), maxG);
        float d0 = depthTex.Load(int3(gp, 0));
        float2 mScale = float2(mvScaleX, mvScaleY);
        float2 m0 = motionTex.Load(int3(gp, 0)) * mScale;
        float maxDepthDiff = 0.0;
        float maxMotionDiff = 0.0;
        // Three-ring silhouette + disoccluded-wake check (2 px, 5 px, 10 px) so
        // fast-moving cars under multi-pass DLSSNR don't leave a trailing wake.
        static const int2 kOffsets[12] = {
            int2(-2, 0), int2(2, 0), int2(0, -2), int2(0, 2),
            int2(-5, -5), int2(5, -5), int2(-5, 5), int2(5, 5),
            int2(-10, 0), int2(10, 0), int2(0, -10), int2(0, 10)
        };
        [unroll]
        for (uint i = 0u; i < 12u; ++i)
        {
            int2 np = clamp(gp + kOffsets[i], int2(0, 0), maxG);
            float dn = depthTex.Load(int3(np, 0));
            float2 mn = motionTex.Load(int3(np, 0)) * mScale;
            float denom = max(1.0 - min(d0, dn), 1e-3);
            float dDiff = abs(dn - d0) / denom;
            float mDiff = length(mn - m0);
            // Weight outer rings slightly less so distant background edges don't trigger.
            float ringW = i < 4u ? 1.0 : (i < 8u ? 0.85 : 0.7);
            maxDepthDiff = max(maxDepthDiff, dDiff * ringW);
            maxMotionDiff = max(maxMotionDiff, mDiff * ringW);
        }
        float depthEdge = smoothstep(0.015, 0.08, maxDepthDiff);
        float motionEdge = smoothstep(0.35, 2.0, maxMotionDiff);
        float silhouette = depthEdge * motionEdge;
        delta *= (1.0 - saturate(haloGuard) * 0.95 * silhouette);
    }

    float p = min(origPeak, 1.5);
    float gain = (1.0 + p) * (1.0 + p);
    float3 hdr = max(origSafe + (delta / exposure) * gain, 0.0);
    dst[id.xy] = float4(hdr, origPx.a);
}
