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
DXR_META SurfaceAtlasOffset = TextureSlotCount * TextureMetaStride;

#undef DXR_META
#ifdef __cplusplus
}
#endif
#endif
