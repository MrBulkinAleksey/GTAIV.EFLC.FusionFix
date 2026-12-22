// Directional densities for diffuse transport. All densities are conditional
// on sampling the diffuse lobe. Its selection probability is in throughput.
#ifdef __cplusplus
#include <cmath>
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

// Non-delta direct and sampled lobes use the same minimum slope.
DXR_MIS float GgxAlpha(float roughness)
{
    float a = roughness*roughness;
    return a < 0.004f ? 0.004f : a;
}

DXR_MIS float GgxDistribution(float a2, float nh)
{
    float nh2 = nh*nh;
    float q = (1.0f-nh2) + a2*nh2;
    return a2 / (3.14159265f*q*q);
}

#ifdef __cplusplus
inline float GgxSmithRoot(float a2, float cosine)
{
    return std::sqrt(a2+(1.0f-a2)*cosine*cosine);
}
#else
float GgxSmithRoot(float a2, float cosine)
{
    return sqrt(a2+(1.0f-a2)*cosine*cosine);
}
#endif

// The reflected visible-normal PDF is D*G1(v)/(4*nv). Cancel nv
// analytically before dividing, including for nearly tangent rays.
DXR_MIS float GgxVisibleDensity(float distribution, float nv, float rootV)
{
    return distribution / (2.0f*(nv+rootV));
}

// BRDF * nl divided by the conditional PDF, excluding Fresnel and
// multiple scattering. The remaining Smith ratio G2/G1 is in [0,1].
DXR_MIS float GgxVisibleWeight(float nv, float nl, float rootV, float rootL)
{
    return nl*(nv+rootV) / (nl*rootV+nv*rootL);
}

// det is the projected parallelogram area. A triangle covers half of it.
DXR_MIS float MeshDensityFromDistanceSquared(float probability, bool rectangle, float distanceSquared, float det)
{
    return det >= 1e-8f ? probability * (rectangle ? 1.0f : 2.0f) * distanceSquared / det : 0.0f;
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

// Stay just inside the strict blocker boundary even when TMax is inclusive.
// The extra margin is below four micrometres at the 16 m guide range.
DXR_MIS float SingleEmitterLimit(float distanceToLayer, bool controlled)
{
    return distanceToLayer - EmitterTolerance(controlled) - distanceToLayer * 2.0e-7f;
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
// Normalize before squaring for tiny or grazing light sources.
DXR_MIS float PowerFactor(float p, float q, bool guide)
{
    if (q <= 0.0f) return guide ? 0.0f : 1.0f;
    float ratio = p > q ? q/p : p/q;
    float square = ratio*ratio;
    return (guide ? ratio : (p > q ? 1.0f : square))/(1.0f+square);
}

// Density relative to the original cosine distribution. The azimuth
// sectors have equal cosine mass, so the ratios average to exactly one.
DXR_MIS float SectorRatio(float mass, float total)
{
    return total > 0.0f ? 0.5f+4.0f*mass/total : 1.0f;
}

// Coarse diffuse hits skip the finish map. Their dry masonry model
// bottoms out at 0.67, below the general broad dielectric threshold.
DXR_MIS float TailMinimumRoughness(DXR_MIS_UINT family)
{
    return (family & 524288u) ? 0.67f : 0.72f;
}

DXR_MIS float TailJacobian(float previous, float current)
{
    if (previous < 0.00001f || current < 0.00001f) return 0.0f;
    float ratio = current/previous;
    return ratio >= 0.5f && ratio <= 2.0f ? ratio : 0.0f;
}

DXR_MIS float PairProbability(float first, float second)
{
    float sum = first+second;
    return sum > 0.0f ? 0.125f+0.75f*(first/sum) : 0.5f;
}

DXR_MIS float EmitterBalance(float cosine, float density, bool power = false)
{
    if (power) return PowerFactor(cosine,density,false);
    return density > 0.0f ? cosine/(cosine+density) : 1.0f;
}

DXR_MIS float GuideFactor(float cosine, float density, bool paired, bool power = false)
{
    if (density <= 0.0f) return 0.0f;
    if (paired && power) return PowerFactor(cosine,density,true);
    if (paired) return EmitterBalance(cosine,density);
    return cosine >= density ? 1.0f : cosine/density;
}

#undef DXR_MIS_UINT
#undef DXR_MIS
#ifdef __cplusplus
}
#endif
