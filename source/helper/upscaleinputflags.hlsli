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

// A strict majority of the neighbours that exist in the active rectangle.
// The interior requires five votes, a straight edge three and a corner two.
INPUT_SHARED bool ThinForeground(INPUT_UINT farther, INPUT_UINT x, INPUT_UINT y, INPUT_UINT width, INPUT_UINT height)
{
    INPUT_UINT columns = 1u + (x > 0u ? 1u : 0u) + (x + 1u < width ? 1u : 0u);
    INPUT_UINT rows = 1u + (y > 0u ? 1u : 0u) + (y + 1u < height ? 1u : 0u);
    return 2u * farther >= columns * rows;
}

// Reactive starts at alpha and only grows. Even a saturated HDR peak
// cannot raise it unless half the neighbourhood coverage exceeds it.
INPUT_SHARED float InputHighlightWeight(bool gatherAlpha, float coverage, float reactive)
{
    float weight = coverage * 0.5f;
    return gatherAlpha && weight > reactive ? weight : 0.0f;
}

// A short pan can move the previous position outside the active rectangle
// even when both normalized motion components are much smaller than one.
INPUT_SHARED bool InputPositionInside(float x, float y, INPUT_UINT width, INPUT_UINT height)
{
    return x >= 0.0f && x < float(width) && y >= 0.0f && y < float(height);
}

INPUT_SHARED bool InputBorrowInside(float x, float y, int dx, int dy, INPUT_UINT width, INPUT_UINT height)
{
    return InputPositionInside(x, y, width, height) &&
           InputPositionInside(x + float(dx), y + float(dy), width, height);
}

// A slight depth slope across the receiver is not a silhouette. Protect
// actual foreground edges, thin objects and transparent receivers.
INPUT_SHARED bool AllowReflectionMotion(int nearCount, bool thin, float alpha, bool receiverInside)
{
    return !nearCount && !thin && alpha < 0.1f && receiverInside;
}

#undef INPUT_SHARED
#undef INPUT_UINT
#ifdef __cplusplus
}
#endif
#endif
