#ifndef RASTER_HISTORY_HLSLI
#define RASTER_HISTORY_HLSLI

// Test a continuous position before rounding to a texel or subtracting
// half a pixel for bilinear filtering. The active image can be smaller
// than the allocation, particularly during dynamic resolution changes.
#ifdef __cplusplus
namespace RasterHistory
{
inline constexpr bool InsideRaster(float x, float y, unsigned width, unsigned height)
#else
bool InsideRaster(float x, float y, float width, float height)
#endif
{
    return x >= 0.0f && x < float(width) && y >= 0.0f && y < float(height);
}

// The glass pass reuses the colour in place. Its half-resolution
// texels can span more than two render pixels at odd resolutions.
#ifdef __cplusplus
inline constexpr
#endif
bool SameGlassTexelAxis(float delta, float renderExtent, float glassExtent)
{
    float offset = delta * glassExtent;
    float radius = 0.5f * renderExtent;
    return offset >= -radius && offset < radius;
}

// A previous sample must be visible both before and after the raster
// offset. Intersect the two intervals in jittered pixel coordinates.
// Both bounds are uniform across the dispatch.
#ifdef __cplusplus
inline constexpr
#endif
bool InsideHistoryAxis(float pixel, float extent, float rasterOffset)
{
    float first = rasterOffset > 0.0f ? rasterOffset : 0.0f;
    float end = extent + (rasterOffset < 0.0f ? rasterOffset : 0.0f);
    return pixel >= first && pixel < end;
}

// For equal-sized histories subtract the sampling lattice shift before
// evaluating speed. Keep the original projected position for texture reads.
#ifdef __cplusplus
inline constexpr float MotionFromRaster(float delta, float currentOffset, float previousOffset)
#else
float2 MotionFromRaster(float2 delta, float2 currentOffset, float2 previousOffset)
#endif
{
    return delta - (previousOffset - currentOffset);
}

// MotionUV clamps to one viewport and writes (1,1) behind the eye.
// Test before jitter, which can pull a saturated vector back on screen.
#ifdef __cplusplus
inline constexpr
#endif
bool MotionWithinViewport(float x, float y)
{
    return x > -1.0f && x < 1.0f && y > -1.0f && y < 1.0f;
}

// A two-dimensional motion vector has no depth component. Trust the
// camera's depth prediction within one pixel of the receiver. For
// homogeneous offsets the radius is scaled by the same clip W ratio.
#ifdef __cplusplus
inline constexpr
#endif
bool FollowsCameraProjection(float dx, float dy, float pixelScale)
{
    return pixelScale > 0.0f && dx * dx + dy * dy < pixelScale * pixelScale;
}

#ifdef __cplusplus
inline constexpr
#endif
float ReceiverHistoryDepth(float cameraDepth, float currentDepth, float dx, float dy)
{
    return FollowsCameraProjection(dx,dy,1.0f) ? cameraDepth : currentDepth;
}

// Compare projections of the same contact in previous raster pixels.
// Both include the same jitter, so only motion relative to the camera
// counts against the one-pixel tolerance.
#ifdef __cplusplus
inline constexpr
#endif
bool ScreenContactMatches(float cameraX, float cameraY, float receiverX, float receiverY)
{
    float dx = receiverX - cameraX;
    float dy = receiverY - cameraY;
    return FollowsCameraProjection(dx,dy,1.0f);
}

// Only the glossy end of the range exports reflected motion. Positive
// confidence is linear in receiver roughness, so the upscaler can recover
// the finish without sampling the normal and material ID a second time.
#ifdef __cplusplus
inline constexpr float ReflectionMotionRange = 0.25f;
inline constexpr
#else
static const float ReflectionMotionRange = 0.25f;
#endif
float ReflectionMotionConfidence(float roughness)
{
    const float weight = 1.0f - roughness / ReflectionMotionRange;
#ifdef __cplusplus
    return weight < 0.f ? 0.f : weight > 1.f ? 1.f : weight;
#else
    return saturate(weight);
#endif
}

#ifdef __cplusplus
inline constexpr
#endif
bool ExportsHitMotion(float travel, float roughness, bool emission)
{
    return !emission && travel > 0.0f && roughness < ReflectionMotionRange;
}

#ifdef __cplusplus
inline constexpr
#endif
float ReflectionMotionGloss(float baseGloss, float confidence)
{
    // Keep the host gloss for mirrors, whose traced roughness has a floor.
    const float finish = 1.0f - (1.0f - confidence) * ReflectionMotionRange;
    return confidence > 0.0f && finish > baseGloss ? finish : baseGloss;
}

// Standard perspective depth, before transparent geometry. The tolerance
// scales with reciprocal distance so an ordinary slope keeps its own motion.
#ifdef __cplusplus
inline constexpr
#endif
float InputDepthTolerance(float depth)
{
    float tolerance = (1.0f-depth)*0.04f;
    return tolerance > 1e-6f ? tolerance : 1e-6f;
}

#ifdef __cplusplus
inline constexpr
#endif
bool InputForeground(float candidate, float depth, float tolerance)
{
    return candidate > 0.0f && candidate < depth-tolerance;
}

// Standard depth reserves zero. Sort all positive samples first, then
// compare just the closest two with the receiver's foreground cutoff.
// A sample outside the cutoff cannot displace one inside it.
#ifdef __cplusplus
inline constexpr
#endif
float InputDonorDepth(float sampleDepth, float receiver)
{
    return sampleDepth > 0.0f ? sampleDepth : receiver;
}

// The receiver is inside the image. An immediate neighbour can cross
// only the boundary in the direction of its offset. The unrolled 3x3
// gather can share the same four axis comparisons across all taps.
#ifdef __cplusplus
inline constexpr
#endif
bool HistoryNeighbourAxis(float centre, float texel, int offset)
{
    return offset < 0 ? centre >= texel : (offset > 0 ? centre + texel < 1.0f : true);
}

// The local resolve sees normalized coordinates. A positive sum means
// a strict majority of the visible neighbours are behind the receiver,
// just like ThinForeground on the helper's integer grid.
#ifdef __cplusplus
inline constexpr
#endif
float HistoryDepthVote(bool inside, float depth, float farLimit)
{
    return inside ? (depth > farLimit ? 1.0f : -1.0f) : 0.0f;
}

#ifndef __cplusplus
// Strict depth comparisons keep the first equal-depth donor. Prefer an
// edge neighbour to a corner without changing the nearest-depth test.
static const int2 ForegroundOffsets[8] =
{
    int2( 0,-1), int2(-1, 0), int2( 1, 0), int2( 0, 1),
    int2(-1,-1), int2( 1,-1), int2(-1, 1), int2( 1, 1)
};
#endif

// Start both depths at the receiver. Two foreground votes must support
// the nearest layer, even when a thinner object crosses a wider one.
struct ForegroundDepths
{
    float closest, second;
};

#ifdef __cplusplus
inline constexpr
#endif
ForegroundDepths AddForegroundDepth(ForegroundDepths depths, float candidate)
{
    const float farther = candidate < depths.closest ? depths.closest : candidate;
    depths.second = farther < depths.second ? farther : depths.second;
    depths.closest = candidate < depths.closest ? candidate : depths.closest;
    return depths;
}

#ifdef __cplusplus
inline constexpr
#endif
bool ForegroundSupported(ForegroundDepths depths, float receiver)
{
    return InputForeground(depths.second, receiver, InputDepthTolerance(receiver)) &&
           depths.second - depths.closest <= InputDepthTolerance(depths.closest);
}

// On a logarithmic depth buffer a fixed difference represents a distance
// ratio. Both neighbours must clear the edge and belong to the same layer.
#ifdef __cplusplus
inline constexpr
#endif
bool SteadyForegroundSupported(ForegroundDepths depths, float receiver, float edge)
{
    return receiver - depths.second > edge && depths.second - depths.closest <= edge;
}

#ifdef __cplusplus
}
#endif

#endif
