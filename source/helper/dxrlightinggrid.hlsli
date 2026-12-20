// Invert LightingPixel at pixel centres. The last two samples are only
// one pixel apart when the extent is odd and this phase uses offset 1.
// Callers reject projections outside the image before clamping to its grid.
#ifdef __cplusplus
namespace DxrReflections
{
inline constexpr float LightingCoordinate(float projected, unsigned extent, unsigned offset)
#else
float LightingCoordinate(float projected, uint extent, uint offset)
#endif
{
    float last = float((extent - 1u) >> 1u);
    float coord = (projected - 0.5f - float(offset)) * 0.5f;
    if ((extent & offset) && coord > last - 1.0f)
        coord += coord - (last - 1.0f);
    return coord < 0.0f ? 0.0f : coord > last ? last : coord;
}
#ifdef __cplusplus
}
#endif
