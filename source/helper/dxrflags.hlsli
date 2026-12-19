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

// hybridInfo.x. Bits 4..7 contain independent camera pressure in eighths.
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

// hybridInfo.y mirrors the complete camera sampling mask.
DXR_FLAG SampleDirect = 1u;
DXR_FLAG SampleSecondary = 2u;
DXR_FLAG SampleTree = 4u;
DXR_FLAG MovingShadows = 8u;
DXR_FLAG MirrorLayer = 16u;
DXR_FLAG ReferenceFrame = 32u;
DXR_FLAG SampleDiffuseContinuation = 64u;
DXR_FLAG NoFilmLighting = 4096u;

DXR_FLAG SkipDiffuseCache = 65536u;
DXR_FLAG SkipScreenLookup = 131072u;
DXR_FLAG SkipWorldInterpolation = 262144u;
DXR_FLAG ExactReflectionLights = 524288u;

DXR_FLAG ConfidenceCache = 1048576u;
DXR_FLAG AdaptiveGi = 2097152u;
DXR_FLAG RegularizePaths = 4194304u;
DXR_FLAG LampVisibility = 8388608u;
DXR_FLAG GuideLamps = 16777216u;
DXR_FLAG AdaptiveDi = 33554432u;
DXR_FLAG VariableGiRate = 67108864u;
DXR_FLAG PairedIrradiance = 134217728u;
DXR_FLAG CoarseIrradiance = 268435456u;
DXR_FLAG SobolCamera = 536870912u;
DXR_FLAG BlueCamera = 1073741824u;
DXR_FLAG RoughParent = 2147483648u;

// hybridInfo.z selects where a replay applies the optional sampler.
DXR_FLAG DomainDiffuse = 1u;
DXR_FLAG DomainGlossy = 2u;
DXR_FLAG DomainSun = 4u;
DXR_FLAG DefaultDomains = DomainDiffuse | DomainGlossy | DomainSun;
DXR_FLAG DomainArea = 8u;
DXR_FLAG DomainDi = 16u;
DXR_FLAG DomainGi = 32u;
DXR_FLAG DomainRoulette = 64u;
DXR_FLAG DomainChecker = 128u;
DXR_FLAG AllowedDomains = DefaultDomains | DomainArea | DomainDi | DomainGi | DomainRoulette | DomainChecker;

// The low byte of hybridInfo.z remains the sampling domain mask.
DXR_FLAG StudyPowerMis = 1u;
DXR_FLAG StudyPairLights = 2u;
DXR_FLAG StudyMaterialRis = 4u;
DXR_FLAG StudyFreshDi = 8u;
DXR_FLAG StudyRedistribute = 16u;
DXR_FLAG StudySkipDirection = 32u;
DXR_FLAG StudySkipMaterial = 64u;
DXR_FLAG StudySkipLobe = 128u;
DXR_FLAG StudyPathGuide = 256u;
DXR_FLAG StudyDiffuseTail = 512u;
DXR_FLAG StudyResponsive = 1024u;
DXR_FLAG StudyFallback = 2048u;
DXR_FLAG StudySurfaceMotion = 4096u;
DXR_FLAG StudyNoDemod = 8192u;
DXR_FLAG StudyNeural = 16384u;
DXR_FLAG StudyTrainOnly = 32768u;
DXR_FLAG StudyGlossyPrefix = 524288u;
DXR_FLAG StudyStorage = StudyPathGuide | StudyDiffuseTail;

// Two generations of uint4 records in a single GPU buffer.
DXR_FLAG WorldSlots = 1048576u;
DXR_FLAG FilmLightingSlots = 262144u;
DXR_FLAG WorldCacheBytes = 2u*(WorldSlots+FilmLightingSlots)*16u;
DXR_FLAG StudySlots = 65536u;
DXR_FLAG StudyBankRecords = 2u*StudySlots;
DXR_FLAG StudyBytes = 2u*StudyBankRecords*16u;

// ExecuteIndirect for visibility and shadow casters. Root slots 2, 3, 4
// supply two GPU addresses and two constants before the Draw arguments.
DXR_FLAG RasterDrawBytes = 40u;

// One dispatch argument record per batch per queue. The two first-lobe
// lists and the water/film pair interleave their records.
DXR_FLAG DispatchRow = 256u;
DXR_FLAG HitPacketBytes = 48u;
DXR_FLAG PathStateBytes = 24u;
DXR_FLAG MaxHitBatches = 8u;

// Standalone linear outputs, packed above the split mask.
DXR_FLAG CameraSunDiffuse = 1u;
DXR_FLAG CameraSunSpecular = 2u;
DXR_FLAG CameraLocal = 3u;
DXR_FLAG CameraSegmentOne = 4u;
DXR_FLAG CameraSegmentTwo = 5u;
DXR_FLAG CameraSegmentThree = 6u;
DXR_FLAG CameraFilm = 7u;
DXR_FLAG CameraGlass = 8u;
DXR_FLAG CameraMedium = 9u;
DXR_FLAG CameraFill = 10u;
DXR_FLAG CameraMaterial = 11u;
DXR_FLAG CameraValidity = 12u;
DXR_FLAG CameraEmitterMis = 13u;
DXR_FLAG CameraEmitterCosine = 14u;
DXR_FLAG CameraEmitterGlossy = 15u;

// The sampled glossy cone adds 0.06 * roughness squared to the
// camera cone. Restrict parent meshes to roughness of at least 0.5.
#ifdef __cplusplus
inline constexpr bool WideGlossyCone(float spread, float pixelCone)
#else
bool WideGlossyCone(float spread, float pixelCone)
#endif
{
    return spread >= pixelCone+0.015f;
}

// A diffuse event broadens the incoming footprint. Keep near-delta
// reflectors and uninterrupted glossy chains at authored roughness.
#ifdef __cplusplus
inline constexpr float PathRoughness(float authored, unsigned segment, bool previousGlossy)
#else
float PathRoughness(float authored, uint segment, bool previousGlossy)
#endif
{
    if (!segment || previousGlossy || authored <= 0.065f) return authored;
    float minimum = segment == 1u ? 0.18f : 0.28f;
    return authored < minimum ? minimum : authored;
}

// Zero bytes select the interactive defaults. A 100% floor leaves the
// random stream intact while disabling rejection and weight amplification.
#ifdef __cplusplus
inline constexpr float SecondSurvival(float peak, unsigned policy)
#else
float SecondSurvival(float peak, uint policy)
#endif
{
    float percent = float((policy >> 8u) & 255u);
    float lower = percent > 0.0f ? percent/100.0f : 0.5f;
    return peak >= 0.25f ? 1.0f : (4.0f*peak > lower ? 4.0f*peak : lower);
}

#ifdef __cplusplus
inline constexpr float ThirdSurvival(float peak, unsigned policy)
#else
float ThirdSurvival(float peak, uint policy)
#endif
{
    float percent = float((policy >> 16u) & 255u);
    if (percent == 100.0f) return 1.0f;
    float lower = percent > 0.0f ? percent/100.0f : 0.12f;
    return peak > 0.90f ? 0.90f : (peak > lower ? peak : lower);
}

// Shared between visibility, GI storage and reprojection. Low bit is X.
#ifdef __cplusplus
inline constexpr unsigned CameraPhase(unsigned serial, bool lastX, bool lastY, bool reverseOrder = false)
#else
uint CameraPhase(uint serial, bool lastX, bool lastY, bool reverseOrder)
#endif
{
    if (lastX && lastY) return 0u;
    if (lastX) return (serial & 1u) << 1u;
    if (lastY) return serial & 1u;
    // Reverse the traversal without changing parity or the refresh period.
    serial = (serial ^ ((serial >> 1u) & 1u)) & 3u;
    return reverseOrder ? ((serial&1u)<<1u) | (serial>>1u) : serial;
}

// Appended to the existing sampling counters. The C++ CSV schema uses
// the same list. Each FrameEvent call must use a wave-uniform index.
#define DXR_PT_EVENTS(X) \
    X(GiFresh,50,gi_fresh) \
    X(GiAboveLegacy,51,gi_above_legacy) \
    X(ZeroHemisphere,52,zero_hemisphere) \
    X(ZeroThroughput,53,zero_throughput) \
    X(ZeroFace,54,zero_face) \
    X(RefreshDiffuse,55,refresh_diffuse) \
    X(RefreshGlossy,56,refresh_glossy) \
    X(ReflectedDominant,57,reflected_dominant) \
    X(ReflectedTail,58,reflected_tail) \
    X(GlassWater,59,glass_water) \
    X(WorldEmpty,60,world_empty) \
    X(WorldOtherKey,61,world_other_key) \
    X(WorldStale,62,world_stale) \
    X(ZeroDiffuseAvoided,63,zero_diffuse_avoided) \
    X(QuarterSkipped,64,quarter_skipped) \
    X(QuarterRepaired,65,quarter_repaired) \
    X(ShortPathOne,66,short_path_one) \
    X(ShortPathTwo,67,short_path_two) \
    X(SpatialIrradiance,68,spatial_irradiance) \
    X(ReducedDraws,69,reduced_draws) \
    X(FarHemisphere,70,far_hemisphere) \
    X(WorldTrusted,71,world_trusted) \
    X(WorldUncertain,72,world_uncertain) \
    X(WorldChanged,73,world_changed) \
    X(GiTap,74,gi_taps) \
    X(GiReduced,75,gi_reduced) \
    X(GiTrace,76,gi_trace) \
    X(GiFailed,77,gi_failed) \
    X(GiConnected,78,gi_connected) \
    X(RegularizedGlossy,79,regularized_glossy) \
    X(LampHintTest,80,lamp_hint_test) \
    X(LampHintHit,81,lamp_hint_hit) \
    X(LampHintStore,82,lamp_hint_store) \
    X(LampHintExpired,83,lamp_hint_expired) \
    X(LampPair,84,lamp_pair) \
    X(LampRetry,85,lamp_retry) \
    X(LampDiscount,86,lamp_discount) \
    X(DiTap,87,di_taps) \
    X(DiAccepted,88,di_accepted) \
    X(DiReduced,89,di_reduced) \
    X(DiRemapped,90,di_remapped) \
    X(RateFull,91,rate_full) \
    X(RateHalf,92,rate_half) \
    X(RateQuarter,93,rate_quarter) \
    X(RateDeferred,94,rate_deferred) \
    X(MeshNeeTrace,95,mesh_nee_trace) \
    X(MeshNeeLit,96,mesh_nee_lit) \
    X(SunServed,97,sun_served) \
    X(WorldSecondProbe,98,world_second_probe) \
    X(WorldSecondHit,99,world_second_hit) \
    X(WorldSecondWrite,100,world_second_write) \
    X(WorldSparseHit,101,world_sparse_hit) \
    X(WorldTwoMetres,102,world_2m) \
    X(WorldFourMetres,103,world_4m) \
    X(WorldParentTest,104,world_parent_test) \
    X(WorldParentHit,105,world_parent_hit) \
    X(SobolPath,106,sobol_path) \
    X(SobolSun,107,sobol_sun) \
    X(BluePath,108,blue_path) \
    X(BlueSun,109,blue_sun) \
    X(RoughParentRay,110,rough_parent_ray) \
    X(DetailedGlossyRay,111,detailed_glossy_ray) \
    X(WorldSecondTag,112,world_second_tag) \
    X(ScreenAttempt,113,screen_attempt) \
    X(EndpointProbe,114,endpoint_probe) \
    X(EndpointProbeHit,115,endpoint_probe_hit) \
    X(WorldTransient,116,world_transient) \
    X(FilmTransient,117,film_transient) \
    X(SequenceArea,118,sequence_area) \
    X(SequenceDi,119,sequence_di) \
    X(SequenceGi,120,sequence_gi) \
    X(SequenceShort,121,sequence_short) \
    X(SequenceLong,122,sequence_long) \
    X(PtTraceOne,123,pt_trace_one) \
    X(PtTraceTwo,124,pt_trace_two) \
    X(PtTraceThree,125,pt_trace_three) \
    X(PtWeakWeight,126,pt_weak_weight) \
    X(PtHighWeight,127,pt_high_weight) \
    X(PtClipped,128,pt_clipped) \
    X(PtEndCover,129,pt_end_cover) \
    X(PtEndMiss,130,pt_end_miss) \
    X(PtEndWater,131,pt_end_water) \
    X(PtEndTicker,132,pt_end_ticker) \
    X(PtEndCache,133,pt_end_cache) \
    X(PtEndDepth,134,pt_end_depth) \
    X(PtEndAngle,135,pt_end_angle) \
    X(PtEndWeight,136,pt_end_weight) \
    X(PtEndFace,137,pt_end_face) \
    X(PtEndPacking,138,pt_end_packing) \
    X(PtEndSignal,139,pt_end_signal) \
    X(PtThirdEligible,140,pt_third_eligible) \
    X(PtThirdSkipped,141,pt_third_skipped) \
    X(GuideWaterClip,142,guide_water_clip) \
    X(GuideThinBlock,143,guide_thin_block) \
    X(GuideBeyond,144,guide_beyond) \
    X(CosineBeyond,145,cosine_beyond) \
    X(AreaSamples,146,area_samples) \
    X(AreaTrace,147,area_trace) \
    X(AreaLit,148,area_lit) \
    X(ScoredPair,149,scored_pair) \
    X(MaterialOffers,150,material_offers) \
    X(RateReassigned,151,rate_reassigned) \
    X(GuideObserved,152,guide_observed) \
    X(GuideTrained,153,guide_trained) \
    X(GuideSampled,154,guide_sampled) \
    X(TailStored,155,tail_stored) \
    X(TailTested,156,tail_tested) \
    X(TailVisible,157,tail_visible) \
    X(TailAccepted,158,tail_accepted) \
    X(AlphaCandidate,159,alpha_candidate) \
    X(AlphaTexture,160,alpha_texture) \
    X(ValidBlackDiffuse,161,black_diffuse) \
    X(ValidBlackSpecular,162,black_specular) \
    X(InvalidLengths,163,invalid_lengths) \
    X(VirtualMotion,164,virtual_motion) \
    X(ForcedDisocclusion,165,forced_disocclusion) \
    X(NetworkProbe,166,network_probe) \
    X(NetworkReuse,167,network_reuse) \
    X(NetworkTrain,168,network_train) \
    X(NetworkReset,169,network_reset) \
    X(NetworkCollision,170,network_collision) \
    X(GlossyTailTest,171,glossy_tail_test) \
    X(GlossyTailHit,172,glossy_tail_hit) \
    X(RateFirst,173,rate_first) \
    X(RateJump,174,rate_jump) \
    X(RateEdge,175,rate_edge)
#define DXR_EVENT_ID(symbol,index,column) DXR_FLAG symbol = index;
DXR_PT_EVENTS(DXR_EVENT_ID)
#undef DXR_EVENT_ID
#ifndef __cplusplus
#undef DXR_PT_EVENTS
#endif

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
