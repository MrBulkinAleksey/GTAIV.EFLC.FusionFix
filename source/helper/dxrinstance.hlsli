#ifndef DXR_INSTANCE_LAYOUT
#define DXR_INSTANCE_LAYOUT

// Byte offsets into the InstanceMeta buffer used by visibility, skinning
// and ray queries. The host checks every field against the C++ layout.
#ifdef __cplusplus
namespace DxrScene
{
#define DXR_META inline constexpr unsigned
#define DXR_META_UINT unsigned
#define DXR_META_FN inline constexpr
#else
#define DXR_META static const uint
#define DXR_META_UINT uint
#define DXR_META_FN
#endif

// A pane can receive a dedicated reflection and transmit other rays.
// The combined mask still describes one instance in the pane TLAS.
DXR_META StorefrontMask = 0x02u;
DXR_META ThinPaneMask = 0x08u;
DXR_META PaneMask = StorefrontMask | ThinPaneMask;
DXR_META MainInstanceMask = 1u | ThinPaneMask | 16u | 32u | 64u | 128u;

// Inline queries have no shader table. Use bit zero of the instance
// contribution to request object coordinates for deferred diffuse hits.
DXR_META LocalHitPosition = 1u;

// InstanceID addresses the metadata row, even in compacted TLAS lists.
// Reserve at most 255 rows between the actor prefix and the world.
DXR_META_FN DXR_META_UINT MetaWorldBase(DXR_META_UINT prefix)
{
    return (prefix + 255u) & ~255u;
}

// Cached shadow hints can outlive a change in the actor count. Exclude
// both the unused gap and the retired end before reading a triangle.
DXR_META_FN bool LiveMetaRow(DXR_META_UINT row, DXR_META_UINT bounds)
{
    DXR_META_UINT prefix = bounds >> 16u;
    return row < (bounds & 65535u) && (row < prefix || row >= MetaWorldBase(prefix));
}

#undef DXR_META_UINT
#undef DXR_META_FN

DXR_META MetaStride = 168u;
DXR_META MetaTriangleOffset = 0u;
DXR_META MetaAlbedoAndFlags = 4u;
DXR_META MetaDiffuseTexSlot = 8u;
DXR_META MetaMeshSlot = 12u;
DXR_META MetaUvOffset = 16u;
DXR_META MetaColorOffset = 20u;
DXR_META MetaTangentOffset = 24u;
DXR_META MetaMaterialSlots = 28u;
DXR_META MetaPrevious = 32u;
DXR_META MetaMotionFrame = 80u;
DXR_META MetaMotionAndNormals = 84u;
DXR_META MetaBlockerInfo = 88u;
DXR_META MetaExtraFlags = 92u;
DXR_META MetaSurface = 96u;
DXR_META MetaLayers = 100u;
DXR_META MetaTint = 104u;
DXR_META MetaDamage = 108u;
DXR_META MetaCurrent = 112u;
DXR_META MetaHistoryOwner = 160u;
DXR_META MetaPoseDeltaOffset = 164u;

// One scale and four packed 8x8 coverage words per bindless slot.
DXR_META TextureSlotCount = 8192u;
DXR_META TextureMetaStride = 20u;
DXR_META TextureOpacityOffset = 4u;

#undef DXR_META
#ifdef __cplusplus
}
#endif
#endif
