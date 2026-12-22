#ifndef DXR_INSTANCE_LAYOUT
#define DXR_INSTANCE_LAYOUT

// Byte offsets into the InstanceMeta buffer used by visibility, skinning
// and ray queries. The host checks every field against the C++ layout.
#ifdef __cplusplus
namespace DxrScene
{
#define DXR_META inline constexpr unsigned
#else
#define DXR_META static const uint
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
// Every tracked instance belongs to the dynamic prefix, refreshed as a
// unit. One frame stamp validates the table, zero means no row history.
DXR_META MotionStationary = 1u;
DXR_META MotionReproject = 2u;
DXR_META MetaMotionKind = 80u;
DXR_META MetaNormalOffset = 84u;
DXR_META MetaBlockerInfo = 88u;
DXR_META MetaExtraFlags = 92u;
DXR_META MetaSurface = 96u;
DXR_META MetaLayers = 100u;
DXR_META MetaTint = 104u;
DXR_META MetaDamage = 108u;
DXR_META MetaCurrent = 112u;
DXR_META MetaHistoryOwner = 160u;
DXR_META MetaPoseDeltaOffset = 164u;

// MetaExtraFlags repacks the low byte. Higher material bits retain their
// scene packet values even if the vertex stream has no visibility data.
DXR_META MetaVertexVisibility = 128u;
DXR_META MetaMasonry = 1u << 19;
DXR_META MetaPavement = 1u << 23;

#ifdef __cplusplus
inline constexpr bool WorldReflectionSurface(unsigned family, bool staticBuilding, bool moving, bool customPbr)
#else
bool WorldReflectionSurface(uint family, bool staticBuilding, bool moving, bool customPbr)
#endif
{
    return !moving && !customPbr && ((family & MetaVertexVisibility) != 0u ||
        (staticBuilding && (family & (MetaMasonry | MetaPavement)) != 0u));
}

// One scale and four packed 8x8 coverage words per bindless slot.
DXR_META TextureSlotCount = 8192u;
DXR_META TextureMetaStride = 20u;
DXR_META TextureOpacityOffset = 4u;

#undef DXR_META
#ifdef __cplusplus
}
#endif
#endif
