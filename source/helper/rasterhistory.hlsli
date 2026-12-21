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
bool InsideRaster(float x, float y, uint width, uint height)
#endif
{
    return x >= 0.0f && x < float(width) && y >= 0.0f && y < float(height);
}
#ifdef __cplusplus
}
#endif

#endif
