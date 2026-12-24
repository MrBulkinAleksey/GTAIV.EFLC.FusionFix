#ifndef UPSCALE_INPUT_FLAGS
#define UPSCALE_INPUT_FLAGS

#include "rasterhistory.hlsli"

#ifdef __cplusplus
namespace UpscaleInput
{
using RasterHistory::FollowsCameraProjection;
using RasterHistory::InsideRaster;
using RasterHistory::InputDepthTolerance;
using RasterHistory::InputForeground;
using RasterHistory::ForegroundDepths;
using RasterHistory::AddForegroundDepth;
using RasterHistory::ForegroundSupported;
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
static INPUT_SHARED const INPUT_UINT OutputLighting = 1u << 5;
static INPUT_SHARED const INPUT_UINT InputInterpolation = 1u << 6;
static INPUT_SHARED const INPUT_UINT InputCaster = 1u << 7;
static INPUT_SHARED const INPUT_UINT InputCasterHistory = 1u << 8;
static INPUT_SHARED const INPUT_UINT InputSunMotion = 1u << 9;
static INPUT_SHARED const INPUT_UINT ProfileCaster = 1u << 10;
static INPUT_SHARED const INPUT_UINT CasterBins = 6u;
static INPUT_SHARED const INPUT_UINT CasterStripes = 64u;

// FSR frame interpolation pairs the nearest depth in a 3x3 block with
// motion at that coordinate. Pre-dilation would give the next row of
// road a tyre vector at road depth. Still repair non-finite inputs.
INPUT_SHARED bool AllowMotionDilation(INPUT_UINT features, bool thin, bool receiverInside, bool finiteMotion)
{
    return !thin && (!finiteMotion || (receiverInside && !(features & InputInterpolation)));
}

#ifdef __cplusplus
// The host supplies bounded UV motion. Transparency alone has no output
// without masks, reflection motion or shadow lighting. Keep the normal
// preparation path for incomplete captures and any additional features.
inline constexpr bool CanSkipInputDispatch(unsigned features, bool partialMotion)
{
    return !partialMotion && (features & ~InputTransparency) == InputInterpolation;
}

enum class ShadowPass { None, Shared, Dedicated };

// Only direct inputs can defer the entire operation until after upscale.
// A prepared reflection or mask still needs the in-place shadow variant.
inline constexpr ShadowPass SelectShadowPass(bool direct, bool shared, bool dedicated)
{
    if (direct && dedicated) return ShadowPass::Dedicated;
    return shared ? ShadowPass::Shared : ShadowPass::None;
}
#endif

// Highlights follow the SDK colour even when the optional history pair
// could not be allocated. Only a writable pair can reuse previous lighting.
INPUT_SHARED INPUT_UINT LightingFeatures(bool litSceneAvailable, bool gatherAlpha, bool store, bool reuse)
{
    if (!litSceneAvailable) return 0u;
    if (!store) return gatherAlpha ? InputLighting : 0u;
    return InputLighting | OutputLighting | (reuse ? InputLightingHistory : 0u);
}

// A dedicated shadow pass without a matching previous light field
// only seeds history. Generation can still read the host's motion SRV.
INPUT_SHARED bool WritesPreparedMotion(bool shadowOnly, INPUT_UINT features)
{
    return !shadowOnly || (features & InputLightingHistory) != 0u;
}

// Motion has already been applied in current raster units. The previous
// raster offset includes the source pixel origin as well as jitter.
INPUT_SHARED float LightingHistoryPixel(float position, float previousScale, float previousOffset)
{
    return position * previousScale + previousOffset;
}

// Standard depth reserves zero. Keep invalid samples distinct from sky
// in the signed half-float history, including when both frames are invalid.
INPUT_SHARED float LightingInverseDepth(float z, float inverseRange, float inverseFar)
{
    if (!(z > 0.f && z <= 1.f)) return -1.f;
    return z == 1.f ? 0.f : (1.f - z) * inverseRange + inverseFar;
}

// Compare reciprocal depths in the current camera. Multiplying the
// previous sample by the clip W ratio avoids a per-pixel division.
// Zero denotes sky. A mismatched sky or behind-eye sample has no history.
INPUT_SHARED float LightingDepthError(float current, float previous, float wRatio, float dx, float dy, float tolerance)
{
    if (current == 0.f && previous == 0.f && wRatio > 0.f) return 0.f;
    if (!(current > 0.f && previous > 0.f && wRatio > 0.f)) return 2.f * tolerance;
    // A moving object can follow the eye. Use its own depth when the
    // camera and receiver disagree by a pixel in homogeneous coordinates.
    bool followsCamera = FollowsCameraProjection(dx,dy,wRatio);
    float delta = previous * (followsCamera ? wRatio : 1.f) - current;
    return delta < 0.f ? -delta : delta;
}

// A strict majority of the neighbours that exist in the active rectangle.
// The interior requires five votes, a straight edge three and a corner two.
INPUT_SHARED bool ThinForeground(INPUT_UINT farther, INPUT_UINT x, INPUT_UINT y, INPUT_UINT width, INPUT_UINT height)
{
    INPUT_UINT columns = 1u + (x > 0u ? 1u : 0u) + (x + 1u < width ? 1u : 0u);
    INPUT_UINT rows = 1u + (y > 0u ? 1u : 0u) + (y + 1u < height ? 1u : 0u);
    return 2u * farther >= columns * rows;
}

// These contributions only raise the existing masks. A motion vector
// can still be needed independently of its contribution to either mask.
static INPUT_SHARED const float LightingMaskLimit = 0.75f;

INPUT_SHARED float ForegroundMaskLimit(bool thin)
{
    return thin ? 0.18f : 0.45f;
}

INPUT_SHARED bool ReflectionCanRaiseMasks(float confidence, float reactive, float coverage, bool differentMotion)
{
    return (differentMotion && reactive < confidence) || coverage < 0.5f * confidence;
}

// Reactive starts at alpha and only grows. Even a saturated HDR peak
// cannot raise it unless half the neighbourhood coverage exceeds it.
INPUT_SHARED float InputHighlightWeight(bool gatherAlpha, float coverage, float reactive)
{
    float weight = coverage * 0.5f;
    return gatherAlpha && weight > reactive ? weight : 0.0f;
}

// All motion candidates are projected into unjittered current-grid pixels.
// Intersect the previous camera and raster rectangles once per frame, with
// the previous sample offset converted back to the current pixel scale.
struct MotionWindow
{
    float left, top, right, bottom;
};

#ifdef __cplusplus
inline constexpr MotionWindow PreviousMotionWindow(unsigned width, unsigned height,
    float scaleX, float scaleY, float offsetX, float offsetY)
{
    const float x = offsetX / scaleX, y = offsetY / scaleY;
    return {x < 0.f ? -x : 0.f, y < 0.f ? -y : 0.f,
        float(width) - (x > 0.f ? x : 0.f), float(height) - (y > 0.f ? y : 0.f)};
}
#endif

INPUT_SHARED bool MotionVisible(float x, float y, MotionWindow bounds)
{
    return x >= bounds.left && y >= bounds.top && x < bounds.right && y < bounds.bottom;
}

// Compare the measured previous position to the camera projection at
// this tap. Even one static road has a velocity gradient during a turn.
INPUT_SHARED bool StaticShadowReceiver(float oldX, float oldY, float clipX, float clipY, float clipW)
{
    return FollowsCameraProjection(clipX - clipW*oldX, clipY - clipW*oldY, clipW);
}

INPUT_SHARED bool InputBorrowInside(float x, float y, int dx, int dy, MotionWindow bounds)
{
    return MotionVisible(x,y,bounds) && MotionVisible(x + float(dx),y + float(dy),bounds);
}

// A broad foreground edge can have only one to three background taps.
// Interpolation may pair the edge vector with its depth for any of those
// neighbours. Keep that vector on the physical surface, even on a glossy rim.
INPUT_SHARED bool ReflectionSilhouette(INPUT_UINT features, bool thin, INPUT_UINT farther)
{
    return thin || ((features & InputInterpolation) != 0u && farther != 0u);
}

INPUT_SHARED bool ReflectionMotionCandidate(bool foreground, bool silhouette, bool receiverInside)
{
    return !foreground && !silhouette && receiverInside;
}

INPUT_SHARED bool AllowReflectionMotion(bool foreground, bool silhouette, float alpha, bool receiverInside)
{
    return ReflectionMotionCandidate(foreground, silhouette, receiverInside) && alpha < 0.1f;
}

// The local edge can only lower this bound. Reject a bad tracked
// sample before fetching another pixel of depth and lighting.
static INPUT_SHARED const float ShadowMinEvidence = 0.035f;
static INPUT_SHARED const float ShadowLocalRadiusSq = 64.f * 64.f;
static INPUT_SHARED const float ShadowMaxRadiusSq = 128.f * 128.f;

INPUT_SHARED float ShadowMismatch(float current, float tracked)
{
    return 2.f * (tracked > current ? tracked - current : current - tracked);
}

// Only negative half-float encodings from -2 through the largest finite
// magnitude are available. Reserve 120 codes for the signed lighting delta
// used by the upscaler and seven bits for the compressed scene brightness.
INPUT_SHARED INPUT_UINT PackCasterLight(float delta, float brightness)
{
    const float d = delta > 1.f ? 96.f + (delta-1.f)*(23.f/3.f) : (delta+1.f)*48.f;
    const INPUT_UINT level = INPUT_UINT(d+0.5f);
    return 0xc000u | (level << 7u) | INPUT_UINT(brightness*127.f+0.5f);
}

INPUT_SHARED float UnpackLightingDelta(INPUT_UINT bits)
{
    const float level = float((bits >> 7u) & 127u);
    return level > 96.f ? 1.f + (level-96.f)*(3.f/23.f) : level/48.f - 1.f;
}

INPUT_SHARED float CasterBrightness(INPUT_UINT bits)
{
    return float(bits & 127u)/127.f;
}

// A pixel on the retained side can still donate its road velocity
// during nearest-depth dilation. Find the swept strip on the other side.
INPUT_SHARED bool CasterReverseSweep(bool priorValid, float current, float prior, float tracked)
{
    const float contrast = prior > current ? prior-current : current-prior;
    return !priorValid || contrast-ShadowMismatch(current,tracked) <= 0.055f;
}

// The same road point must change appreciably. The translated samples
// must match both sides of that change, even on a wide sweep.
INPUT_SHARED float CasterEdgeWeight(float current, float opposite, float prior, float tracked)
{
    const float change = prior-current;
    if (!((opposite-current)*change > 0.f)) return 0.f;
    const float contrast = change > 0.f ? change : -change;
    const float a = ShadowMismatch(current,tracked);
    const float b = ShadowMismatch(prior,opposite);
    const float evidence = contrast - (a > b ? a : b);
    if (!(evidence > 0.055f)) return 0.f;
    return evidence >= 0.12f ? 1.f : (evidence-0.055f)/0.065f;
}

// In the reverse direction it is the other receiver that must have
// changed. Its old road sample and our tracked sample may land in
// different texels on sloping ground. Both must support the same edge.
INPUT_SHARED float CasterReverseWeight(float current, float opposite, float tracked, float oldRoad, float oldSide)
{
    const float road = CasterEdgeWeight(opposite,current,oldRoad,oldSide);
    const float moving = CasterEdgeWeight(opposite,current,tracked,oldSide);
    return road < moving ? road : moving;
}

INPUT_SHARED bool ShadowMatchPossible(float current, float prior, float tracked)
{
    float contrast = prior > current ? prior - current : current - prior;
    return contrast - ShadowMismatch(current,tracked) > ShadowMinEvidence;
}

// For long sweeps a local gradient alone is ambiguous. Require both
// lighting levels to agree and fade out before the history search ends.
INPUT_SHARED float ShadowSweepWeight(float pixelsSquared, float current, float opposite, float prior, float tracked)
{
    if (pixelsSquared <= ShadowLocalRadiusSq) return 1.f;
    if (!(pixelsSquared < ShadowMaxRadiusSq && current < ShadowMinEvidence && prior < ShadowMinEvidence &&
        ShadowMismatch(current,tracked) < ShadowMinEvidence && ShadowMismatch(opposite,prior) < ShadowMinEvidence)) return 0.f;
    const float fadeStart = 96.f * 96.f;
    return pixelsSquared <= fadeStart ? 1.f : (ShadowMaxRadiusSq-pixelsSquared)/(ShadowMaxRadiusSq-fadeStart);
}

// A fast edge can move past the three-pixel neighbourhood in one frame.
// The near tap may be inside the penumbra. Follow a partial transition
// towards the expected level but reject a reversed edge or an overshoot.
// The caller has already checked the contrast and ShadowMatchPossible.
INPUT_SHARED bool SearchShadowEndpoint(float pixelsSquared, float current, float neighbour, float prior, float tracked)
{
    float remaining = prior - neighbour;
    return pixelsSquared > 9.f && current < ShadowMinEvidence && prior < ShadowMinEvidence &&
        ShadowMismatch(current,tracked) < ShadowMinEvidence &&
        ((neighbour-current)*remaining > 0.f || ShadowMismatch(current,neighbour) < ShadowMinEvidence);
}

// The measured shift is in the previous view. Find the point in the current
// raster that projects onto the old road sample under rotation and zoom
// alone. For a chase parallel to the road, that point is also on the road.
struct ShadowEndpoint
{
    float dx, dy, depthRatio;
};

#ifdef __cplusplus
inline constexpr ShadowEndpoint ProjectShadowEndpoint(const float (&m)[3][4],
#else
ShadowEndpoint ProjectShadowEndpoint(float3x4 m,
#endif
    float oldX, float oldY, float shiftX, float shiftY, float rayW, float cameraW)
{
    // Solve (ray.xy + M.xy * delta) / (ray.w + M.w * delta) = old.
    // Using shift * rayW avoids subtracting two large homogeneous pixels.
    const float a = m[0][0] - oldX*m[2][0], b = m[0][1] - oldX*m[2][1];
    const float c = m[1][0] - oldY*m[2][0], d = m[1][1] - oldY*m[2][1];
    const float det = a*d - b*c;
    ShadowEndpoint result = {0.f,0.f,0.f};
    if (!(det > 1e-6f && cameraW > 0.f && rayW > 0.f)) return result;
    const float scale = rayW / det;
    const float x = (d*shiftX - b*shiftY)*scale;
    const float y = (a*shiftY - c*shiftX)*scale;
    const float w = rayW + m[2][0]*x + m[2][1]*y;
    // Apply the same outer search limit in both views. The two W
    // ratios map the centre's reciprocal depth to the expected endpoint.
    if (!(w > 0.f && x*x + y*y < ShadowMaxRadiusSq)) return result;
    result.dx = x;
    result.dy = y;
    result.depthRatio = w / cameraW;
    return result;
}

// A moving shadow changes the signed lighting contribution on the same
// receiver. Require a nearby edge with the same polarity and a better
// match along the tracked motion than along the receiver motion.
INPUT_SHARED float ShadowEdgeWeight(float current, float neighbour, float prior, float tracked, float pixelsSquared = 0.f)
{
    float change = prior - current;
    float edge = neighbour - current;
    if (!(change * edge > 0.f && (current < -0.06f || prior < -0.06f))) return 0.f;
    float contrast = change < 0.f ? -change : change;
    float local = edge < 0.f ? -edge : edge;
    float mismatch = ShadowMismatch(current,tracked);
    float evidence = (contrast < local ? contrast : local) - mismatch;
    if (!(evidence > ShadowMinEvidence)) return 0.f;
    float weight = evidence < 0.135f ? (evidence - ShadowMinEvidence) * 8.f : 0.8f;
    if (evidence < 0.135f && pixelsSquared <= 9.f) return weight;

    // At a hard edge the neighbour should also match the other side
    // of the previous shadow. Keep the road contribution for highlights
    // or unequal endpoints.
    float opposite = ShadowMismatch(neighbour,prior);
    float error = mismatch > opposite ? mismatch : opposite;
    float light = current > prior ? current : prior;
    if (light > error) error = light;
    if (!(error < ShadowMinEvidence)) return weight;
    float agreement = 1.f - error / ShadowMinEvidence;
    if (evidence >= 0.135f)
    {
        float strength = evidence >= 0.185f ? 1.f : (evidence - 0.135f) * 20.f;
        weight += 0.2f * strength * agreement;
    }

    // At 12 pixels even a perfectly matched 10% shadow used to retain
    // 48% road motion, almost three pixels of midpoint error. Ramp in
    // two-sided support over 3..6 pixels and 3.5..9% effective contrast.
    if (!(pixelsSquared > 9.f && weight < 1.f)) return weight;
    float support = (contrast - error - ShadowMinEvidence) / 0.055f;
    if (!(support > weight)) return weight;
    float speed = pixelsSquared >= 36.f ? 1.f : (pixelsSquared-9.f)/27.f;
    return weight + ((support < 1.f ? support : 1.f)-weight) * speed * agreement;
}

#undef INPUT_SHARED
#undef INPUT_UINT
#ifdef __cplusplus
}
#endif
#endif
