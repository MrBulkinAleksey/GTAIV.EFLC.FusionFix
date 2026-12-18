// Pre-accumulation FP16 encoding. The sign distinguishes freshly
// sampled and reprojected values. Zero is reserved for a missing lobe.
// A valid black sample without a physical distance uses the largest half.
#ifdef __cplusplus
namespace DxrReflections
{
#define DXR_SIGNAL inline constexpr
#else
#define DXR_SIGNAL
#endif

DXR_SIGNAL float EncodeBounce(float distanceHit)
{
    return distanceHit > 0.0f ? (distanceHit < 65472.0f ? distanceHit : 65472.0f) : 65504.0f;
}

DXR_SIGNAL bool HasBounce(float encoded)
{
    return encoded != 0.0f && encoded >= -65504.0f && encoded <= 65504.0f;
}

DXR_SIGNAL float BounceDistance(float encoded)
{
    float distanceHit = encoded < 0.0f ? -encoded : encoded;
    return distanceHit < 65504.0f ? distanceHit : 0.0f;
}

#undef DXR_SIGNAL
#ifdef __cplusplus
}
#else
static const float MissingBounce = 0.0;

float4 FreshSignal(float3 rgb, float distanceHit)
{
    return float4(rgb,EncodeBounce(distanceHit));
}

float4 HeldSignal(float4 previous)
{
    return previous.w > 0.0 ? float4(previous.rgb,-previous.w) : 0.0;
}
#endif
