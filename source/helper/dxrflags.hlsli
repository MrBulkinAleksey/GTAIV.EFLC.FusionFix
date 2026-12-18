#ifndef DXR_CAMERA_FLAGS
#define DXR_CAMERA_FLAGS

#ifdef __cplusplus
namespace DxrReflections
{
#define DXR_FLAG inline constexpr unsigned
#else
#define DXR_FLAG static const uint
#endif

// giMode. The low two bits encode the reservoir mode for both renderers.
DXR_FLAG RasterGiSeed = 1u << 0;
DXR_FLAG RasterGiReuse = 1u << 1;
DXR_FLAG RasterHistoryValid = 1u << 2;
DXR_FLAG RasterSpatial = 1u << 3;
DXR_FLAG RasterAdaptive = 1u << 4;
DXR_FLAG RasterRepair = 1u << 5;
DXR_FLAG RasterIndependent = 1u << 6;
DXR_FLAG RasterStaticHistory = 1u << 7;
DXR_FLAG RasterTileQueue = 1u << 8;
DXR_FLAG RasterBounceCache = 1u << 9;
DXR_FLAG RasterWorldCache = 1u << 10;
DXR_FLAG RasterLayerMotion = 1u << 11;
DXR_FLAG RasterEffectLayer = 1u << 12;
DXR_FLAG RasterFastDiffuse = 1u << 13;
DXR_FLAG RasterDemod = 1u << 14;
DXR_FLAG RasterCompact = 1u << 15;
DXR_FLAG RasterPrimary = 1u << 16;
DXR_FLAG RasterWideFilter = 1u << 17;
DXR_FLAG RasterExportGuides = 1u << 18;
DXR_FLAG RasterPostFx = 1u << 19;
DXR_FLAG RasterHud = 1u << 20;
DXR_FLAG RasterClouds = 1u << 21;
DXR_FLAG RasterFinalFilter = 1u << 22;
DXR_FLAG RasterNrd = 1u << 23;
DXR_FLAG RasterWavefront = 1u << 24;
DXR_FLAG RasterDirectHistory = 1u << 25;
DXR_FLAG RasterParticleBins = 1u << 26;
DXR_FLAG RasterResetSky = 1u << 27;
DXR_FLAG RasterBackground = 1u << 28;
DXR_FLAG RasterDecalLayer = 1u << 29;
DXR_FLAG RasterCoverageLayer = 1u << 30;
DXR_FLAG RasterDecalGloss = 1u << 31;
DXR_FLAG RasterGiMask = RasterGiSeed | RasterGiReuse;

// hybridInfo.x. Bits 4..7 contain diffuse pressure in eighths.
DXR_FLAG HybridPressureShift = 4u;
DXR_FLAG HybridPressureMask = 15u;
DXR_FLAG HybridMaps = 1u;
DXR_FLAG HybridFilm = 2u;
DXR_FLAG HybridGI = 4u;
DXR_FLAG HybridCensus = 8u;
DXR_FLAG HybridFullPressure = 128u;
DXR_FLAG HybridVolumes = 256u;
DXR_FLAG HybridDiffuseRate = 512u;
DXR_FLAG HybridFilmRate = 1024u;

// Bits 11..25 mirror the camera sampling mask. Only some bits are consumed on the GPU.
DXR_FLAG HybridSamplingShift = 11u;
DXR_FLAG SampleDirect = 1u << HybridSamplingShift;
DXR_FLAG SampleSecondary = 2u << HybridSamplingShift;
DXR_FLAG SampleTree = 4u << HybridSamplingShift;
DXR_FLAG MovingShadows = 8u << HybridSamplingShift;
DXR_FLAG MirrorLayer = 16u << HybridSamplingShift;
DXR_FLAG ReferenceFrame = 32u << HybridSamplingShift;
DXR_FLAG SampleDiffuseContinuation = 64u << HybridSamplingShift;
DXR_FLAG NoFilmLighting = 4096u << HybridSamplingShift;

// Visibility receives the byte offset of six five-word groups. The
// sampling counters directly follow them in the same profiling buffer.
DXR_FLAG ProfileGroupWords = 6u*5u;
DXR_FLAG HiZCandidatesIndex = 48u;
DXR_FLAG HiZOversizeIndex = 49u;

#undef DXR_FLAG
#ifdef __cplusplus
}
#endif
#endif
