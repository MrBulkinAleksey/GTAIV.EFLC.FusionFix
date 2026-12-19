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
static DXR_SHARED const DXR_UINT EventCount = 68u;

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

#undef DXR_UINT
#undef DXR_SHARED
#ifdef __cplusplus
}
#endif
#endif
