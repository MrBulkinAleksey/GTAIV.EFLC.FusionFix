cbuffer Constants : register(b0)
{
    uint width;
    uint height;
    uint reset;
};

Texture2D<float4> src : register(t0);
RWTexture2D<float4> dst : register(u0);
RWStructuredBuffer<float> exposureBuf : register(u1);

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

groupshared float sLogLuma[256];

// Estimates smoothed frame exposure from a 16x16 log-luminance grid so the
// neural network always sees a well-exposed mid-range image in dark interiors
// and bright daylight alike.
[numthreads(16, 16, 1)]
void NrProxyExposure(uint3 tid : SV_GroupThreadID, uint gi : SV_GroupIndex)
{
    uint2 p = uint2(((tid.x * 2u + 1u) * width) / 32u, ((tid.y * 2u + 1u) * height) / 32u);
    p = min(p, uint2(max(width, 1u) - 1u, max(height, 1u) - 1u));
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
// sRGB proxy for neural rendering networks that expect encoded [0, 1] colour.
[numthreads(8, 8, 1)]
void NrProxyEncode(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= width || id.y >= height) return;
    float3 c = src.Load(int3(id.xy, 0)).rgb;
    c = float3(
        isfinite(c.x) ? max(c.x, 0.0) : 0.0,
        isfinite(c.y) ? max(c.y, 0.0) : 0.0,
        isfinite(c.z) ? max(c.z, 0.0) : 0.0);
    float exposure = clamp(exposureBuf[0], 0.05, 16.0);
    float3 scaled = c * exposure;
    float peak = max(scaled.r, max(scaled.g, scaled.b));
    float3 mapped = scaled / (1.0 + peak);
    dst[id.xy] = float4(LinearToSrgb(mapped), 1.0);
}

// Highlight-safe inverse of NrProxyEncode: reconstructs linear HDR from the
// network's delta in mapped space using a capped inverse-Reinhard Jacobian so
// midtones keep full neural contrast while bright sky/highlights never amplify
// the network's internal noise field by 1/(1 - peak)^2.
[numthreads(8, 8, 1)]
void NrProxyDecode(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= width || id.y >= height) return;
    float4 origPx = dst[id.xy];
    float3 origSafe = float3(
        isfinite(origPx.x) ? max(origPx.x, 0.0) : 0.0,
        isfinite(origPx.y) ? max(origPx.y, 0.0) : 0.0,
        isfinite(origPx.z) ? max(origPx.z, 0.0) : 0.0);
    float3 srgb = src.Load(int3(id.xy, 0)).rgb;
    srgb = float3(
        isfinite(srgb.x) ? saturate(srgb.x) : 0.0,
        isfinite(srgb.y) ? saturate(srgb.y) : 0.0,
        isfinite(srgb.z) ? saturate(srgb.z) : 0.0);
    float exposure = clamp(exposureBuf[0], 0.05, 16.0);
    float3 origScaled = origSafe * exposure;
    float origPeak = max(origScaled.r, max(origScaled.g, origScaled.b));
    float3 origMapped = origScaled / (1.0 + origPeak);
    float3 nrMapped = SrgbToLinear(srgb);
    float3 delta = nrMapped - origMapped;
    float p = min(origPeak, 1.5);
    float gain = (1.0 + p) * (1.0 + p);
    float3 hdr = max(origSafe + (delta / exposure) * gain, 0.0);
    dst[id.xy] = float4(hdr, origPx.a);
}
