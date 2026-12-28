cbuffer Constants : register(b0)
{
    uint width;
    uint height;
};

Texture2D<float4> src : register(t0);
RWTexture2D<float4> dst : register(u0);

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

static const float kProxyExposure = 2.5;

// Reversible scene-referred linear HDR -> display-referred sRGB proxy for
// neural rendering networks that expect encoded [0, 1] colour. The exposure
// lift keeps dark interiors out of the FP8 shadow noise floor.
[numthreads(8, 8, 1)]
void NrProxyEncode(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= width || id.y >= height) return;
    float3 c = src.Load(int3(id.xy, 0)).rgb;
    c = float3(
        isfinite(c.x) ? max(c.x, 0.0) : 0.0,
        isfinite(c.y) ? max(c.y, 0.0) : 0.0,
        isfinite(c.z) ? max(c.z, 0.0) : 0.0);
    float3 scaled = c * kProxyExposure;
    float3 mapped = scaled / (1.0 + scaled);
    dst[id.xy] = float4(LinearToSrgb(mapped), 1.0);
}

// Inverse of NrProxyEncode: maps the network's sRGB output back to linear HDR
// while preserving the destination alpha channel.
[numthreads(8, 8, 1)]
void NrProxyDecode(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= width || id.y >= height) return;
    float3 srgb = src.Load(int3(id.xy, 0)).rgb;
    srgb = float3(
        isfinite(srgb.x) ? saturate(srgb.x) : 0.0,
        isfinite(srgb.y) ? saturate(srgb.y) : 0.0,
        isfinite(srgb.z) ? saturate(srgb.z) : 0.0);
    float3 mapped = min(SrgbToLinear(srgb), 0.998);
    float3 hdr = mapped / (kProxyExposure * max(1.0 - mapped, 1e-4));
    float a = dst[id.xy].a;
    dst[id.xy] = float4(hdr, a);
}
