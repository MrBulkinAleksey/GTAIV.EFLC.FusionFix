// Directional densities for diffuse transport. All densities are conditional
// on sampling the diffuse lobe. Its selection probability is in throughput.
#ifdef __cplusplus
namespace DxrReflections
{
#define DXR_MIS inline constexpr
#else
#define DXR_MIS
#endif

DXR_MIS float CosineDensity(float nl)
{
    return nl > 0.0f ? nl*0.31830988618f : 0.0f;
}

// det is the projected parallelogram area. A triangle covers half of it.
DXR_MIS float MeshDensity(float probability, bool rectangle, float distanceToPlane, float det)
{
    return probability * (rectangle ? 1.0f : 2.0f) * distanceToPlane * distanceToPlane / det;
}

DXR_MIS float SignDensity(float area, float axisCosine)
{
    return 1.0f / (area*axisCosine*axisCosine*axisCosine);
}

// With p = cos/pi and guide density q, the cosine sample carries p/(p+q).
// The guide carries (p/q) * q/(p+q), the same multiplier. A guide without
// a companion retains the bounded p/q estimate used by terminal lighting.
DXR_MIS float EmitterBalance(float cosine, float density)
{
    return density > 0.0f ? cosine/(cosine+density) : 1.0f;
}

DXR_MIS float GuideFactor(float cosine, float density, bool paired)
{
    if (density <= 0.0f) return 0.0f;
    if (paired) return EmitterBalance(cosine,density);
    return cosine >= density ? 1.0f : cosine/density;
}

#undef DXR_MIS
#ifdef __cplusplus
}
#endif
