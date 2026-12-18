// Pre-accumulation encoding in FP16. Traced distances stop at 65472.
// A selected BSDF sample rejected before traversal is a valid zero with
// no hit distance. Opposite lobes and checkerboard holes can be repaired.
static const float MissingBounce = -65504.0;
static const float ZeroBounce = 65504.0;

float4 FreshSignal(float3 rgb, float distanceHit)
{
    return float4(rgb,distanceHit > 0.0 ? distanceHit : ZeroBounce);
}

float4 HeldSignal(float4 previous)
{
    return previous.w > 0.0 ? float4(previous.rgb,-previous.w) : 0.0;
}

bool HasBounce(float encoded)
{
    return encoded != 0.0 && encoded != MissingBounce;
}

float BounceDistance(float encoded)
{
    return abs(encoded) < ZeroBounce ? abs(encoded) : 0.0;
}
