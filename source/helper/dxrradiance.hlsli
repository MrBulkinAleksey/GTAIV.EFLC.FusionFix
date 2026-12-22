// Persistent world-space radiance cache (0.25 m road cells, 0.5 m elsewhere, quantized normal, symmetric 6:6:6 HDR)
static const uint3 RadiancePrimes = uint3(73856093u,19349663u,83492791u);

uint RadianceSurface(uint slot, float3 normal, bool frontFace)
{
    const int3 nb = clamp(int3(round(normal * 2.0)), -2, 2);
    const uint normalId = uint(nb.x + 2) + uint(nb.y + 2) * 5u + uint(nb.z + 2) * 25u;
    return Hash(slot * 65537u + normalId * 17u + (frontFace ? 0x9e3779b9u : 0u));
}

uint RadianceKey(int3 cell, uint slot, float3 normal, bool frontFace)
{
    uint3 xyz = asuint(cell) * RadiancePrimes;
    return Hash(xyz.x ^ xyz.y ^ xyz.z ^ RadianceSurface(slot, normal, frontFace));
}

// Both caches interpolate four corners. Sort axis steps with the fractions
// so equal coordinates retain XYZ order for either address representation.
float4 TetrahedralWeights(float3 f, inout uint3 stride)
{
    if (f.x < f.y) { f.xy = f.yx; stride.xy = stride.yx; }
    if (f.y < f.z) { f.yz = f.zy; stride.yz = stride.zy; }
    if (f.x < f.y) { f.xy = f.yx; stride.xy = stride.yx; }
    // Subtract the sorted fractions directly so tied axes skip the tap exactly.
    return float4(1.0 - f.x, f.x - f.y, f.y - f.z, f.z);
}

uint2 RadianceTexel(uint key)
{
    return uint2((key & 1023u) * 2u, (key >> 10) & 1023u);
}

void PublishRadiance(uint2 at, uint tag, uint now, float3 color)
{
    if (!all(isfinite(color))) return;
    uint3 rgb = uint3(round(PackCacheHdr(color*0.25)*63.0));
    uint unused;
    InterlockedExchange(radianceCache[at],(tag<<18u)|(rgb.b<<12u)|(rgb.g<<6u)|rgb.r,unused);
    InterlockedExchange(radianceCache[at+uint2(1,0)],(now<<14u)|tag,unused);
}

float3 DecodeRadiance(uint packed)
{
    float3 rgb = float3(packed & 63u,(packed>>6u)&63u,(packed>>12u)&63u)/63.0;
    return UnpackCacheHdr(rgb)*4.0;
}

void StoreRadiance(uint key, float3 color)
{
    const uint2 at = RadianceTexel(key);
    const uint old = radianceCache[at];
    const uint stamp = radianceCache[at + uint2(1u, 0u)];
    const uint now = RadianceTime(frame);
    const uint last = stamp >> 14u;
    if (ValidRadiance(old,stamp,ScreenRadianceTag(key,last),now,7u))
    {
        if (last == now) return;
        const float3 previous = DecodeRadiance(old);
        // A newly cast shadow or a change of light colour invalidates the old estimate.
        const float delta = RadiancePeak(abs(previous - color)) / (0.08 + max(RadiancePeak(previous), RadiancePeak(color)));
        color = lerp(color, previous, 0.65 * (1.0 - smoothstep(0.15, 0.55, delta)));
    }
    PublishRadiance(at,ScreenRadianceTag(key,now),now,color);
}

bool ReadRadiance(uint key, out float3 color, uint lifetime, out uint age)
{
    age = 0u;
    CountEvent(7);
    const uint2 at = RadianceTexel(key);
    const uint packed = radianceCache[at];
    const uint stored = radianceCache[at + uint2(1u, 0u)];
    if (!ValidRadiance(packed,stored,ScreenRadianceTag(key,stored >> 14u),RadianceTime(frame),lifetime))
    {
        color = 0.0;
        return false;
    }
    CountEvent(6);
    age = RadianceTime(frame) - (stored >> 14u);
    color = DecodeRadiance(packed);
    return true;
}
