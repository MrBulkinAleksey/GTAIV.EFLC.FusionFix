#ifndef DXR_SHADOW_LAYOUT
#define DXR_SHADOW_LAYOUT

// Shared atlas for the host, caster passes and receiver lookups.
#ifdef __cplusplus
namespace DxrReflections::ShadowLayout
{
using uint = unsigned;
struct ShadowRect { uint x,y,size; };
#define DXR_TABLE inline constexpr
#define DXR_ADDRESS constexpr
#else
typedef uint3 ShadowRect;
#define DXR_TABLE static const
#define DXR_ADDRESS
#endif

DXR_TABLE uint SunLevels = 5u;
DXR_TABLE uint MovingLampStart = 64u;
DXR_TABLE uint MovingFaceStart = 2u+6u*MovingLampStart;
DXR_TABLE uint LampWidth = 3072u;

// Allow filtering and blending at the 12/40/100/250/600 m boundaries.
DXR_TABLE float SunExtents[SunLevels] = {14,44,110,275,660};
// Static 0..4, moving 5..9. Lamps occupy [0,3072) x [4096,7168).
DXR_TABLE ShadowRect SunTiles[2*SunLevels] = {
    {0,0,2048},{2048,0,2048},{0,2048,1536},{3072,2048,1024},{0,3584,512},
    {1536,2048,1536},{3072,3072,1024},{3072,4096,768},{3072,4864,512},{3072,5376,256}
};

DXR_ADDRESS float SunExtent(uint level) { return SunExtents[level]; }
DXR_ADDRESS ShadowRect SunAddress(uint layer) { return SunTiles[layer]; }

// Tile numbers 0 and 1 are reserved. Each lamp contributes six faces.
DXR_ADDRESS ShadowRect LampAddress(uint tile)
{
    const uint index = tile-2u;
    const uint start = index<48u ? 0u : (index<192u ? 48u : (index<384u ? 192u : 384u));
    const uint top = start==0u ? 4096u : (start==48u ? 5120u : (start==192u ? 5888u : 6144u));
    const uint side = start==48u ? 128u : (start==192u ? 64u : 256u);
    const uint offset = (index-start)*side;
    const ShadowRect rect = {offset%LampWidth,top+(offset/LampWidth)*side,side};
    return rect;
}

#undef DXR_TABLE
#undef DXR_ADDRESS
#ifdef __cplusplus
}
#endif
#endif
