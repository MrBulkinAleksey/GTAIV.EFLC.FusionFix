#ifndef UPSCALE_INPUT_FLAGS
#define UPSCALE_INPUT_FLAGS

#ifdef __cplusplus
namespace UpscaleInput
{
#define INPUT_UINT unsigned
#define INPUT_SHARED inline constexpr
#else
#define INPUT_UINT uint
#define INPUT_SHARED
#endif

static INPUT_SHARED const INPUT_UINT InputTransparency = 1u << 0;
static INPUT_SHARED const INPUT_UINT InputLighting = 1u << 1;
static INPUT_SHARED const INPUT_UINT InputReflection = 1u << 2;
static INPUT_SHARED const INPUT_UINT OutputMasks = 1u << 3;
static INPUT_SHARED const INPUT_UINT InputLightingHistory = 1u << 4;

INPUT_SHARED float InputDepthTolerance(float depth)
{
    float tolerance = (1.0f-depth)*0.04f;
    return tolerance > 1e-6f ? tolerance : 1e-6f;
}

INPUT_SHARED bool InputForeground(float candidate, float depth, float tolerance)
{
    return candidate > 0.0f && candidate < depth-tolerance;
}

// Reactive starts at alpha and only grows. Even a saturated HDR peak
// cannot raise it unless half the neighbourhood coverage exceeds it.
INPUT_SHARED float InputHighlightWeight(bool gatherAlpha, float coverage, float reactive)
{
    float weight = coverage * 0.5f;
    return gatherAlpha && weight > reactive ? weight : 0.0f;
}

// A slight depth slope across the receiver is not a silhouette. Protect
// actual foreground edges, thin objects and transparent receivers.
INPUT_SHARED bool AllowReflectionMotion(int nearCount, bool thin, float alpha, bool validMotion)
{
    return !nearCount && !thin && alpha < 0.1f && validMotion;
}

#undef INPUT_SHARED
#undef INPUT_UINT
#ifdef __cplusplus
}
#endif
#endif
