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
}
#endif

#endif
