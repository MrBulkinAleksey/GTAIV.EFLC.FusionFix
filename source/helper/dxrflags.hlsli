#ifndef DXR_SURFACE_FLAGS
#define DXR_SURFACE_FLAGS

#ifdef __cplusplus
namespace DxrReflections
{
#define DXR_UINT unsigned
#define DXR_SHARED inline constexpr
#else
#define DXR_UINT uint
#define DXR_SHARED
#endif

static DXR_SHARED const DXR_UINT RasterGiSeed = 1u;
static DXR_SHARED const DXR_UINT RasterGiReuse = 2u;
static DXR_SHARED const DXR_UINT ReflectSurface = 1u << 30;
static DXR_SHARED const DXR_UINT LightSurface = 1u << 31;
static DXR_SHARED const DXR_UINT MirrorSlots = 262144u;
static DXR_SHARED const DXR_UINT EventCount = 72u;

// Distances are in metres. Clamp both the depth search and its growth
// with distance so neighbouring sheets cannot share a broad interval.
DXR_SHARED float ReceiverTolerance(float distanceToEye)
{
    float radius = distanceToEye * 0.003f;
    return radius < 0.025f ? 0.025f : radius > 0.15f ? 0.15f : radius;
}

DXR_SHARED DXR_UINT ReceiverMask(float distanceToEye, float pressure, bool reflection, bool lighting)
{
    if (!(distanceToEye > 0.01f)) return 0u;
    return (reflection && distanceToEye < 45.0f ? ReflectSurface : 0u) |
           (lighting && distanceToEye < 100.0f - 40.0f * pressure ? LightSurface : 0u);
}

// Keep lighting-only requests independent of host gloss. In particular
// SSR-covered pixels may have evaluated roughness without needing DXR.
DXR_SHARED DXR_UINT ReceiverRequest(DXR_UINT consumers, DXR_UINT roughnessByte)
{
    return (consumers & ReflectSurface) ? consumers | ((roughnessByte & 255u) << 22u) : consumers;
}

// A plane witness is only valid on a small, well aligned patch.
DXR_SHARED bool SameReceiverPlane(float alignment, float separation, float radiusSquared)
{
    return alignment > 0.992f && separation < 0.012f && radiusSquared < 0.0625f;
}

// Thin only low-energy proposals. The surviving estimate is divided by
// this probability, independently of the conditional directional MIS PDF.
DXR_SHARED float GuideSurvival(float importance, float pressure)
{
    if (!(pressure > 0.0f) || importance >= 0.08f) return 1.0f;
    float p = importance > 0.0f ? importance * 12.5f : 0.0f;
    return 1.0f - (pressure < 1.0f ? pressure : 1.0f) * 0.75f * (1.0f - p);
}

#undef DXR_UINT
#undef DXR_SHARED
#ifdef __cplusplus
}
#endif
#endif
