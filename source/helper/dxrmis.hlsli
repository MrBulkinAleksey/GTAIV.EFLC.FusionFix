// Directional densities for diffuse transport. All densities are conditional
// on sampling the diffuse lobe. Its selection probability is in throughput.
#ifdef __cplusplus
namespace DxrReflections
{
#define DXR_MIS inline constexpr
#define DXR_MIS_UINT unsigned
#else
#define DXR_MIS
#define DXR_MIS_UINT uint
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

// Both proposals start at the same ray bias. Their far planes can differ.
DXR_MIS bool EmitterOverlap(float distanceToLayer, float otherReach)
{
    return distanceToLayer >= 0.0f && distanceToLayer <= otherReach;
}

DXR_MIS float EmitterTolerance(bool controlled)
{
    return controlled ? 0.001f : 0.03f;
}

DXR_MIS DXR_MIS_UINT InsertControlBit(DXR_MIS_UINT mask, DXR_MIS_UINT slot, bool controlled)
{
    // Match insertion into the four depth-sorted layers, evicting the last.
    DXR_MIS_UINT low = (1u << slot) - 1u;
    return ((mask & low) | ((mask & ~low) << 1u) | (controlled ? 1u << slot : 0u)) & 15u;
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

#undef DXR_MIS_UINT
#undef DXR_MIS
#ifdef __cplusplus
}
#endif
