// DXR 1.1 inline ray-traced reflections in a metre-scale HDR world (cs_6_5).
// - Full-grid rays for smooth receivers (with optional checkerboard on non-anchors), 2x2 anchors for rough receivers
// - On-screen hits read the linear HDR scene with a 4-tap roughness prefilter and feed a persistent world-space
//   radiance cache (0.25 m road cells, 0.5 m elsewhere, quantized normal, symmetric 6:6:6 packing)
// - Off-screen hits read the radiance cache (cell + 3 axis neighbours), falling back to world-rebuilt lighting
//   (ambient + shadowed sun + top-2 shadowed & 1 RIS-sampled local lights + fill lights + GGX highlights with
//   hue-preserving peak rolloff)
// - Sky misses evaluate the horizon-to-zenith gradient and sun disc
// - Mirror-image temporal reprojection for smooth surfaces, variance clamping, and 5x5 roughness bilateral filter.

struct LocalLight
{
    float3 position;
    float inverseRadius;
    float3 color;
    uint flags;          // 1: spot, 2: fill, 4: vehicle, 8: lamp, 16: emergency, 32: window
    float3 direction;
    float outerCos;
    float innerCos;
    float halfSpacing;
    float2 pad;          // window: half-height and pane index + 1, ordinary lamp: pad.y = history identity
};

struct TickerRun
{
    float3 origin;
    float pitch;
    float3 columnStep;
    uint range;
};

struct WindowEmitter
{
    float3 center;
    float halfHeight;
    float2 axis;
    float strength;
    float verticalSign;
    uint slot;
    uint cornerUV, acrossUV, verticalUV;
};

struct AreaEmitter
{
    float3 center; float shape;
    float3 axis; float width;
    float3 color; float height;
    float reach; float3 pad; // element zero carries Effects::AmbientWeights
};
struct SceneSprite
{
    float3 position; float radius;
    float3 color; float opacity;
};
cbuffer SceneEffects : register(b2)
{
    float4 surfaceWetness; // surface films XYZ, active precipitation W
    uint debugView, areaCount, distantCount, particleCount;
    float4 dimmers[256];
    AreaEmitter areaLights[8];
    SceneSprite farLights[128];
    SceneSprite particles[64];
    uint4 farSectors[64];
    float3 waterWind; uint disabledOptimizations;
    float4 particleShape[64];
    float4 blastEvents[8];
    uint4 damageTable[256];
    float3 paintAmbient; float paintSpecularScale;
    float3 paintHemisphere; float paintSunGGX;
    float4 paintLobe; // gain, Fresnel rise, squared stretch, peak
    float4 paintCurve; // diffuse scale, bias, valid, reserved
    float4 wakeGrid;
    uint4 wakeSlopes[1152];
    float4 swellGrid;
    uint4 swellSlopes[1152];
    uint4 tickerCells[256]; // xyz ticker masks, w decal column in visibility grid
    float4 trafficHeights[256];
    uint4 lensHistory[16]; // previous 1-based control row in high half, changed channels in low half
    uint4 lampHistory[16]; // previous one-based aperture index, zero on a change
    uint4 signChanges[4];
    uint nightChanged, blockerCount, reuseBlockers, gridState;
    float3 visibilityOrigin;
    uint uncertainBounds;
    uint4 visibilityColumns[128];
    uint4 fogHeightMasks[18];
    uint4 fogWordMasks[16];
    uint sceneInstanceCount, fogSlices, fogHasLamp, fogCache;
    float3 historyEye; float fogPreviousSlices;
    float2 fogCloudSlope, fogCloudInvStep;
    uint4 fogCloudShade[4];
};

struct EmissionBand
{
    float2 axis;
    float lower, upper;
    float3 solidColour;
    uint revision;
};
struct NormalLayout
{
    float4 mask;
    float threshold;
    uint xBelow, xAbove, yChannel;
};

cbuffer NeeGuides : register(b1)
{
    uint4 neeCells[1024];
    float4 rippleSources[32];
    float4 ripplePower[8];
    uint4 rippleCells[256];
    float4 sprayRadius[8];
    uint4 passOptions; // sharp reflection layer, ShortLightingMode, light hierarchy, optics/spray/LOD flags
    float4 lightNodes[256]; // min position / max power, max position / min inverse radius
    uint4 lightOrder[64];
    uint4 denseLightCells[2];
    uint4 foamRows[72];
    uint4 sprayTiles[64];
    float interiorFactor;
    uint changedCoverage;
    uint guideFeedback; // 0 off, 1 initialise, 2 consume previous frame
    float reuseDistance;
    uint4 probeGeometry[64];
    EmissionBand emissionBands[16];
    NormalLayout normalLayouts[4];
    float3 screenNormalFraction;
    float screenNormalCarry;
    float screenNormalScale, screenNormalBias;
    float coverageRoughness, coverageSpecular;
    uint coverageFamily;
    float cutoutDefault, strandMinified, cutoutJitter;
    float4 cutoutReference;
    float4 spriteSpheres[8];
    uint4 spriteGroups[4]; // two 64-bit masks per register
    uint4 reflectorTiles[18]; // two rows of 64 tiles per register
    uint4 secondaryDistant;
    uint4 primaryShadowMasks[4]; // submission order, then tree order
    uint4 primaryShadowCells[2]; // one bit per coarse XY cell
    float4 waterBounce; // xy source offset per metre, z eye height above plane, w solar gain
    float4 verticalFinish; // min gloss, mask start, inverse mask width, peak gloss
    float4 sprayDrops[192]; // six offsets and opacities per source
    uint4 spriteTextures[64]; // resident slot, UNORM16x2 UV bounds, half2 cosine/sine
    uint4 cellLightWords[16]; // nonempty submission words, one byte per XY cell
    uint4 fogDepthMasks[64]; // two vectors per view-ray interval
};

cbuffer Constants : register(b0)
{
    row_major float4x4 clipToRelativeWorld;
    float4 eyePosition;
    row_major float4x4 worldToClip;
    row_major float4x4 relativeWorldToPreviousClip;
    uint2 renderSize;
    uint frame;
    uint parity;
    float2 jitter;
    float2 previousJitter;
    float3 sunDirection;
    float sunIntensity;
    float3 sunColor;
    float ambientScale;
    float3 skyZenithColor;
    float maxRayDistance;
    float3 skyHorizonColor;
    float fullRoughness;
    float3 ambientColor;
    float glossCutoff;
    float wetness;
    float nearClip;
    float farClip;
    uint flags;          // 1: enabled, 2: fastChecker, 4: historyValid, 8: resetCache
    uint lightCount;
    float storefrontRange;
    float nightEmission;
    float glassRoughness;
    LocalLight lights[256];
    float4 gridOrigin; // xy light grid, z cloud coverage, w SSGI intensity
    uint4 lightMasks[512]; // 16 x 16 cells, eight 32-bit words each
    float4 glassDepth[576];
    float budgetPressure;
    uint cacheEpoch;
    float screenGIRange, screenGIRayLength;
    uint4 cellKeys[64];
    uint waterFlags, waterHistory;
    float waterIntensity;
    uint emissionBandCount;
    uint4 lampIndices[16];
    uint4 lampMasks[128];
    float waterTime;
    uint flashWords;
    uint giMode; // 0 disabled, 1 seed, 2 reuse, 3 deferred hits only
    uint rippleCount;
    float4 signCenters[32]; // xyz world centre, w bounding radius
    float4 signExtents[32]; // xyz world half extents, w active strength
    uint4 signMasks[64];
    float4 emissionRows[1024]; // two rows per draw, w = strength / active state
    uint4 flashMasks[2];
    uint4 tickerInfo; // runs, columns, dots, replay mask and display style
    TickerRun tickerRuns[96];
    uint4 tickerMasks[256]; // 16 columns per vector
    WindowEmitter windows[16];
    uint4 windowMasks[64];
    uint4 previousToCurrent[32]; // eight one-based indices per vector, zero expires a sample
    float4 environmentOrigin; // w = age + 1, zero for full DXR
    float4 environmentBasis;
    float fogLightDensity; // extra direct scattering per metre, independent of extinction
    float fogUniformTransmission;
    uint probeHistory, qualityFlags; // RayTracingQualityDisable mask
};

static const uint FlagTiles = 1u << 17;
static const uint FlagGlassCull = 1u << 18;
static const uint FlagFilter = 1u << 21;
static const uint FlagScreenAO = 1u << 25;
static const uint FlagScreenGI = 1u << 26;
static const uint FlagLightingHistory = 1u << 27;
static const uint FlagProfile = 1u << 22;
static const uint FlagReuseGlass = 1u << 23;
static const uint FlagFastChecker = 2u;
static const uint FlagHistoryValid = 4u;
static const uint FlagEnhancedInputs = 65536u;
static const uint FlagHasSsrMask = 16u;
static const uint FlagHasGlassSceneColor = 64u;
static const uint FlagAdaptive = 8192u;
static const uint FlagRoughRays = 16384u;
static const uint FlagHasDiffuse = 32768u;
static const uint LightFlagVehicle = 4u;
static const uint LightFlagFixedSource = 512u;
static const uint LightFlagDxrContact = 256u;
#include "dxrinstance.hlsli"
#include "dxrflags.hlsli"
#include "reflectionstamp.hlsli"
#include "rasterhistory.hlsli"
#include "dxrmis.hlsli"
static const uint WorldMask = 0x01u;
static const uint CameraMask = 0x20u; // DxrScene::CameraMask
static const uint EmissiveMask = 0x04u;

RaytracingAccelerationStructure scene : register(t0);
RaytracingAccelerationStructure shadowScene : register(t19);
RaytracingAccelerationStructure paneScene : register(t17);
RaytracingAccelerationStructure emitterScene : register(t18);
Texture2D<float> depthTex : register(t1);
Texture2D<float4> sceneColor : register(t2);
Texture2D<float4> gbufferNormal : register(t3);
Texture2D<float4> gbufferSpecular : register(t4);
ByteAddressBuffer surfaceNormals : register(t5);
ByteAddressBuffer instanceMeta : register(t6);
ByteAddressBuffer surfaceUvs : register(t7);
ByteAddressBuffer texturePool : register(t8);
Texture2DArray<float4> surfaceAtlas : register(t21);
SamplerState linearClamp : register(s0);
SamplerState anisoSampler : register(s1);
SamplerState linearSampler : register(s2);
Texture2D<float4> bindlessTextures[TextureSlotCount] : register(t0, space1);
Texture2D<float4> ssrTrace : register(t9);
Texture2D<float4> secondaryColor : register(t10); // pre-fog capture or the current HDR scene
Texture2D<float4> gbufferDiffuse : register(t11);
Texture2D<float2> receiverMotion : register(t12);
Texture2D<float> receiverReactive : register(t13);
Texture2D<float4> waterGuide : register(t14);
Texture2D<float4> environmentMap : register(t16);
Texture2D<float> materialId : register(t15); // null SRV reads as category zero


// Trace and Fill use the output as scratch, then Filter overwrites it after Temporal.
RWTexture2D<float4> outputReflection : register(u0);
RWTexture2D<float4> reflectionGuide : register(u1);
RWTexture2D<float4> previousReflectionColor : register(u2);
RWTexture2D<float4> currentReflectionColor : register(u3);
RWTexture2D<float4> previousReflectionGeometry : register(u4);
RWTexture2D<float4> currentReflectionGeometry : register(u5);
RWTexture2D<uint> radianceCache : register(u6);
RWTexture2D<float4> outputGlassReflection : register(u7);
RWTexture2D<uint> mirrorLayer : register(u27);
RWTexture2D<float> glassHitDistance : register(u26);
// Trace writes hit displacement, with negative w for untraced samples.
// Temporal and Filter replace it with UV motion for enhanced inputs.
RWTexture2D<float4> reflectionMotion : register(u8);

// Header: occupied tiles, SSR skips, reflection, glass, indirect, shadow rays,
// cache hits and probes, emissive rays, eligible pixels, storefront reflections,
// water samples, reflected rays, sun tests, refracted rays and bottom hits,
// reservoir candidates, unmatched candidates, merged samples, reordered merges,
// triangle rays, lit triangle proposals, bounds rays and lit bounds proposals.
// Fresh GI paths, compatible candidates and verified reuse.
// Environment candidates, sky skips, facade skips, shortened rays, fallbacks.
// Counter 52 counts occupied water tiles even without profiling.
// Reflected fog lookups, accepted lookups, fresh reservoirs, successful merges.
// Secondary shadow segments in the grid and verified opaque blockers.
// Slots 64..67 count receiver queries, matches and screen hits for reflections and sun.
// Slots 68..71 count plane reuse, rejected guides, diffuse screen hits and fog guides.
// Slots 80..83 count paired local sources, second aperture tests, partial
// shadows and pairs collapsed to a single significant aperture.
// Slots 86..95 cover GI shading queues, screen-cache ageing,
// directional probe seams, glossy transfers and extended sun reuse.
// View 7 only. Four channel masks and one peak/pixel per channel for each car.
#define LENS_START EventCount
// GPU-only banks, separate from the CPU counter and lens readback.
#define GUIDE_AGES HeaderWords
#define GUIDE_OBSERVATIONS (GUIDE_AGES + GuideTiles)
RWStructuredBuffer<uint> workList : register(u11);
RWStructuredBuffer<uint> dispatchArgs : register(u12);

// One sample per dispatch before tile remapping or lane rejection.
void RecordWave(uint3 id, uint index)
{
    if ((flags & FlagProfile) && all(id == 0u))
        workList[index] = WaveGetLaneCount();
}

void CountEvent(uint index)
{
    if (flags & FlagProfile)
    {
        const uint lanes = WaveActiveCountBits(true);
        if (WaveIsFirstLane()) InterlockedAdd(workList[index], lanes);
    }
}

float Random(inout uint state)
{
    state = Hash(state);
    return (state >> 8) * (1.0 / 16777216.0);
}

// Fixed-point rotations keep subpixel precision over the full frame counter.
float2 DiffuseSample(uint key)
{
    const uint2 stepBits = uint2(0xc13fa9a9u,0x91e10da7u);
    uint2 shift = uint2(Hash(key),Hash(key^0x2d61abcdu));
    uint2 bits = shift + frame*stepBits;
    return (float2(bits>>9u)+0.5)*(1.0/8388608.0);
}

float RadiancePeak(float3 rgb)
{
    return max(rgb.r, max(rgb.g, rgb.b));
}

// Scale all channels by the same reciprocal. The mapped peak is
// peak/(1+peak), so the inverse divides by one minus the squared peak
// of the encoded colour. Keep a finite ceiling after quantization.
float3 PackCacheHdr(float3 linearRgb)
{
    const float3 c = max(linearRgb, 0.0);
    const float peak = RadiancePeak(c);
    if (peak <= 1e-6) return 0.0;
    return sqrt(saturate(c * rcp(1.0 + peak)));
}

float3 UnpackCacheHdr(float3 encoded)
{
    const float3 c = saturate(encoded);
    const float3 sq = c * c;
    const float peak = RadiancePeak(sq);
    if (peak <= 1e-6) return 0.0;
    return sq * rcp(max(1.0 - peak, 0.004));
}

uint PackCacheHdr10(float3 linearRgb, out float3 encoded)
{
    uint3 codes = uint3(round(PackCacheHdr(linearRgb) * 1023.0));
    // The sharp reflection residual must subtract exactly what the reader sees.
    encoded = float3(codes) / 1023.0;
    return CacheHdrWord(codes.x,codes.y,codes.z);
}

uint PackCacheHdr10(float3 linearRgb)
{
    float3 unused;
    return PackCacheHdr10(linearRgb,unused);
}

float3 UnpackCacheHdr10(uint word)
{
    uint3 codes = uint3(word,word >> 10u,word >> 20u) & 1023u;
    return UnpackCacheHdr(float3(codes) / 1023.0);
}

float2 PackOctNormal(float3 n)
{
    n /= max(abs(n.x) + abs(n.y) + abs(n.z), 1e-6);
    if (n.z < 0.0)
        n.xy = (1.0 - abs(n.yx)) * float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
    return n.xy;
}

float3 UnpackOctNormal(float2 e)
{
    float3 n = float3(e.x, e.y, 1.0 - abs(e.x) - abs(e.y));
    if (n.z < 0.0)
        n.xy = (1.0 - abs(n.yx)) * float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
    return normalize(n);
}

float3 UnpackOctUint(uint packed)
{
    const float ox = float(packed & 0xffffu) * (2.0 / 65535.0) - 1.0;
    const float oy = float(packed >> 16) * (2.0 / 65535.0) - 1.0;
    return UnpackOctNormal(float2(ox, oy));
}

float3 DecodeGBufferNormal(float4 g)
{
    float3 n = g.xyz * 2.0 - 1.0;
    if (screenNormalScale > 0.0)
    {
        float3 f = frac(g.w * screenNormalFraction);
        f.xy -= f.yz * screenNormalCarry;
        n = g.xyz * screenNormalScale + f + screenNormalBias;
    }
    const float lenSq = dot(n, n);
    return lenSq > 1e-6 ? n * rsqrt(lenSq) : float3(0.0, 0.0, 1.0);
}

// Orient two-sided surfaces consistently for visibility, shading and
// bilateral reconstruction. The incident vector need not be normalized.
float3 FacingGBufferNormal(int2 pixel, float3 incident)
{
    const float3 n = DecodeGBufferNormal(gbufferNormal[pixel]);
    return dot(n,incident) > 0.0 ? -n : n;
}

float2 ReadNormalChannels(float4 texel, uint layoutIndex)
{
    if (!layoutIndex || layoutIndex > 4u) return texel.rg * 2.0 - 1.0;
    NormalLayout rule = normalLayouts[layoutIndex-1u];
    uint x = dot(texel,rule.mask) <= rule.threshold ? rule.xBelow : rule.xAbove;
    return float2(texel[x & 3u],texel[rule.yChannel & 3u]) * 2.0 - 1.0;
}

float3 EyePosition()
{
    return eyePosition.xyz;
}

// Velocity uses unjittered UVs. History textures use the previous
// frame's sampling lattice, with pixel centres starting at (0.5, 0.5).
float2 PreviousUV(float4 clip)
{
    return clip.xy / max(clip.w, 1e-5) * float2(0.5,-0.5) + 0.5;
}

float2 PreviousRasterFromUV(float2 uv)
{
    return uv * float2(renderSize) + previousJitter;
}

float2 PreviousRaster(float4 clip)
{
    return PreviousRasterFromUV(PreviousUV(clip));
}

bool InsidePreviousRaster(float2 p)
{
    return all(isfinite(p)) && InsideHistoryAxis(p.x, renderSize.x, previousJitter.x) &&
        InsideHistoryAxis(p.y, renderSize.y, previousJitter.y);
}

float2 HistoryMotion(float2 previous, uint2 pixel)
{
    return MotionFromRaster(previous - (float2(pixel) + 0.5), jitter, previousJitter);
}

float2 UnjitteredUV(float2 samplePosition)
{
    return (samplePosition - jitter) / float2(renderSize);
}

// The virtual point extends the incident view ray by the traced distance.
// Roughness perturbs the radiance sample each frame, never the history ray.
float3 VirtualReflectionPoint(float3 relative, float3 view, float travel, float3 normal, float3 offset)
{
    return relative + view * travel + reflect(offset,normal);
}

// The inverse omits eye translation. For perspective rays, homogeneous
// XYZ already points along the ray at unit view depth. The perspective
// divide only matters for positions, including a glass ray's near limit.
float3 ViewRay(float2 uv, out bool valid)
{
    const float2 ndc = uv * float2(2.0,-2.0) + float2(-1.0,1.0);
    const float3 ray = mul(clipToRelativeWorld,float4(ndc,0.0,1.0)).xyz;
    valid = all(isfinite(ray)) && dot(ray,ray) > 1e-12;
    return valid ? ray : 0.0;
}

float4 RasterClip(float2 samplePosition, float z)
{
    const float2 shifted = samplePosition - jitter;
    const float2 ndc = float2(shifted.x * (2.0 / float(renderSize.x)) - 1.0, 1.0 - shifted.y * (2.0 / float(renderSize.y)));
    return float4(ndc, z, 1.0);
}

// World axes, origin at the current eye. Adding and subtracting the eye before
// normalizing a near-plane vector quantizes the direction of distant glass rays.
float4 UnprojectHomogeneous(float2 samplePosition, float z)
{
    return mul(clipToRelativeWorld, RasterClip(samplePosition,z));
}

bool ValidSceneDepth(float z)
{
    return z > 0.0 && z < 0.99999;
}

bool ValidRelativePoint(float4 relative)
{
    return abs(relative.w) > 1e-8 && all(isfinite(relative));
}

float3 RelativePosition(float4 relative, out bool valid)
{
    valid = ValidRelativePoint(relative);
    return valid ? relative.xyz / relative.w : 0.0;
}

// Callers supply an active pixel. Reject off-screen neighbours before
// sampling or use LightingPixel for the clamped last half-resolution cell.
float4 ScenePointAt(int2 pixel, out bool valid)
{
    const float z = depthTex[pixel];
    valid = ValidSceneDepth(z);
    if (!valid) return 0.0;
    const float4 pointH = UnprojectHomogeneous(float2(pixel) + 0.5, z);
    valid = ValidRelativePoint(pointH);
    return pointH;
}

float3 RelativeWorldAt(int2 pixel, out bool valid)
{
    const float4 pointH = ScenePointAt(pixel,valid);
    return valid ? pointH.xyz / pointH.w : 0.0;
}

float ReceiverRoughness(float gloss, float3 worldNormal, out bool reflective)
{
    // Match SSRSurfaceWeight after resolving the optional finish. Wet
    // ground is independent of vertical coatings and keeps its base gloss.
    const bool dryReflective = gloss > glossCutoff;
    const bool wetReflective = wetness > 0.0 && worldNormal.z > 0.75 && gloss > 0.20;
    reflective = dryReflective || wetReflective;
    if (wetReflective)
        gloss = max(gloss, wetness * 0.75 * saturate((worldNormal.z - 0.75) * 4.0));
    return clamp(1.0 - gloss, 0.04, 0.95);
}

bool IsAnchor(uint2 coord)
{
    return all((coord & 1u) == 0u);
}

bool IsRoughSkipped(uint2 coord, float roughness)
{
    const float cutoff = (qualityFlags & DisableSparseSampling) ? fullRoughness : min(fullRoughness, 0.42);
    return !IsAnchor(coord) && roughness >= cutoff;
}

bool IsCheckerSkipped(uint2 coord, float roughness)
{
    const bool allowChecker = ((flags & FlagFastChecker) != 0u) ||
        (roughness >= 0.22 && ((flags & FlagHistoryValid) != 0u) && !(qualityFlags & DisableSparseSampling));
    if (!allowChecker || IsAnchor(coord)) return false;
    if (!CheckerHole(coord.x,coord.y,frame)) return false;
    return roughness < fullRoughness;
}

// 3x3 2px-step normal average (dot > 0.7) to suppress normal-map shimmer under temporal jitter
float3 ReflectionNormal(int2 pixel, float3 centre)
{
    float3 sum = centre;
    [unroll]
    for (int i = 0; i < 9; ++i)
    {
        if (i == 4) continue;
        const int2 tap = clamp(pixel + int2(i % 3 - 1, i / 3 - 1) * 2, int2(0, 0), int2(renderSize) - 1);
        const float3 n = DecodeGBufferNormal(gbufferNormal[tap]);
        if (dot(n, centre) > 0.7)
            sum += n;
    }
    const float lenSq = dot(sum, sum);
    return lenSq > 1e-6 ? sum * rsqrt(lenSq) : centre;
}


// Gather all four signed depths before filtering colour. Both instructions
// use the same mip and UV, including along a roofline. A sky visibility
// test alone never needs the colour or the filtered radial distance.
bool EnvironmentDepths(float3 dir, out float2 uv, out float4 depths)
{
    depths = 0.0;
    uint width, height;
    environmentMap.GetDimensions(width,height);
    uv = 0.5 + float2(dot(dir.xy,environmentBasis.xy),dot(dir.xy,environmentBasis.zw)) *
        (0.5/(1.0+dir.z));
    float2 p = uv * float2(width,height) - 0.5;
    if (!all(p >= 0.0) || !all(p+1.0 < float2(width,height))) return false;
    depths = environmentMap.GatherAlpha(linearClamp,uv);
    return true;
}

// The reflected ray already resolved visibility at its origin.
bool EnvironmentSky(float3 dir, out float3 sky)
{
    sky = 0.0;
    if ((qualityFlags & DisablePaintGlassSky) || environmentOrigin.w <= 0.0 || dir.z <= 0.0) return false;
    float2 uv;
    float4 depths;
    if (!EnvironmentDepths(dir,uv,depths) || any(depths != -1.0)) return false;
    sky = environmentMap.SampleLevel(linearClamp,uv,0.0).rgb;
    if (!all(isfinite(sky)) || RadiancePeak(sky) <= 0.0001) return false;
    sky = max(sky,0.0);
    return true;
}

float3 SkyRadiance(float3 dir, float sunVisibility = 1.0)
{
    const float up = saturate(dir.z);
    const float3 ambFloor = ambientColor * ambientScale;
    const float3 horizon = max(skyHorizonColor, float3(0.05, 0.065, 0.10) * nightEmission + ambFloor * 0.35);
    const float3 zenith = max(skyZenithColor, float3(0.025, 0.04, 0.075) * nightEmission + ambFloor * 0.20);
    float3 sky = lerp(horizon, zenith, pow(up, 0.55));
    if (sunIntensity > 0.0)
    {
        const float sunCos = saturate(dot(dir, sunDirection));
        const float disc = smoothstep(0.9985, 0.9998, sunCos);
        const float halo = pow(sunCos, 64.0) * 0.35;
        sky += sunColor * sunIntensity * (disc * 6.0 + halo) * sunVisibility;
    }
    return max(sky, 0.0);
}

// Glass and mirrors share the captured exterior sky. Keep the optical
// path's sun visibility when the capture ends near the horizon.
float3 OpticalSky(float3 dir, float sunVisibility = 1.0)
{
    float3 sky;
    [branch] if (dir.z > 0.12)
    {
        if (EnvironmentSky(dir,sky))
        {
            [branch] if (dir.z >= 0.28) return sky;
            return lerp(SkyRadiance(dir,sunVisibility),sky,smoothstep(0.12,0.28,dir.z));
        }
    }
    return SkyRadiance(dir,sunVisibility);
}

struct HitInfo
{
    float t;
    float3 worldNormal;
    float3 paneOffset;
    float3 albedo;
    uint slot;
    float specular;
    float metallic;
    bool customPbr;
    float roughness;
    uint coatCode;
    float coatStrength;
    uint flakes;
    bool frontFace;
    bool dynamic;
    bool ticker;
    bool emissionChanged;
    bool staticBuilding;
    float ambientLoss;
    bool dry;
    bool foliage;
    bool textured;
    uint diffuseSlot;
    uint meshKey;
    uint faceOct; // oriented geometric normal, independent of texture and smoothing
    uint triangleKey;
    uint family;
    uint vehicleOwner;
    uint historyOwner;
    float4 motion;
};

float3 RayFace(HitInfo h)
{
    return h.faceOct ? UnpackOctUint(h.faceOct) : h.worldNormal;
}

// Budget for intersection, reconstruction and transform roundoff. In
// particular, do not move a ray sideways along a mapped shading normal.
float OriginBias(float3 pos, float travel)
{
    float3 a = abs(pos);
    float scale = max(max(a.x,a.y),max(a.z,travel));
    return max(0.00015,scale*9.53674316e-7);
}

float TerminatorWeight(HitInfo h, float3 l)
{
    if (!h.faceOct || h.foliage || (h.family & 16384u)) return 1.0;
    float3 face = RayFace(h);
    float discrepancy = saturate(1.0-dot(h.worldNormal,face));
    // Keep the soft wrap of a translucent surface on the unlit side.
    float falloff = smoothstep(-0.02,0.12,dot(face,l));
    return lerp(1.0,falloff,saturate(discrepancy*18.0)*((h.family & 1u) ? 0.65 : 1.0));
}

// Only identified housings can expose a controlled emitter behind the
// nearest solid. Rigid ownership alone also matches opaque panels.
uint EmitterCoverOwner(HitInfo hit)
{
    return (hit.family & (1u << 12)) ? hit.vehicleOwner : 0u;
}

#include "dxrtextures.hlsli"

#include "dxremission.hlsli"

#include "dxrmaterial.hlsli"

#include "dxrtransmission.hlsli"

float3 InspectHit(HitInfo hit, float3 shaded)
{
    if (debugView == 1u) return hit.albedo;
    if (debugView == 2u) return hit.worldNormal * 0.5 + 0.5;
    if (debugView == 3u) return float3(hit.roughness, hit.specular * 4.0, hit.dynamic ? 1.0 : 0.0);
    if (debugView == 4u) return hit.textured ? float3(0.08,0.7,0.2) : float3(1,0,0.6);
    if (debugView == 5u) return frac(float3(0.31,0.53,0.73) * float(firstbithigh(hit.family | 1u) + 1));
    return shaded;
}

bool QueryBlocker(float3 origin, float3 dir, float maxDist, out bool building, out uint key, float minT = ShadowRayMin)
{
    key = 0u;
    building = false;
    if (maxDist <= minT) return false;
    CountEvent(5);
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = dir;
    ray.TMin = minT;
    ray.TMax = maxDist;
    // Keep a single traversal at each call site. A second TraceRayInline
    // here also expands every inlined shadow path in reflection shaders.
    float3 toEye = origin - EyePosition();
    const bool distant = dot(toEye,toEye) > 25.0*25.0;
#if defined(DXR_NRD_DIFFUSE) || defined(DXR_OPAQUE_SHADOWS)
    // Secondary shadows for 1-spp NRD-denoised diffuse GI bounces, coarse volume
    // fog, and irradiance probes never need per-leaf alpha cutout testing; a
    // compile-time FORCE_OPAQUE query keeps traversal purely in hardware.
    RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_FORCE_OPAQUE> masked;
    masked.TraceRayInline(shadowScene, RAY_FLAG_NONE, WorldMask, ray);
    masked.Proceed();
#else
    uint extraFlags = distant ? RAY_FLAG_FORCE_OPAQUE : RAY_FLAG_NONE;
    RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> masked;
    masked.TraceRayInline(shadowScene, extraFlags, WorldMask, ray);
    while (masked.Proceed())
    {
        if (masked.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE) continue;
        const float t = masked.CandidateTriangleRayT();
#if defined(DXR_DIRECT_TRACE) || defined(DXR_COMPACT_TRACE)
        // These reflection kernels inline a shadow query at every secondary
        // light. Keep the base-mip cutout path there. The reflected surface
        // itself and the primary lighting pass retain projected filtering.
        const float footprintDistance = 0.0;
#else
        const float footprintDistance = t;
#endif
        if (AcceptCandidateAlpha(masked.CandidateInstanceID(),masked.CandidatePrimitiveIndex(),
                masked.CandidateTriangleBarycentrics(),dir,footprintDistance,distant || t > 18.0))
            masked.CommitNonOpaqueTriangleHit();
    }
#endif
    if (masked.CommittedStatus() != COMMITTED_TRIANGLE_HIT) return false;
    uint instanceId = masked.CommittedInstanceID();
    uint info = instanceMeta.Load(instanceId * MetaStride + MetaBlockerInfo);
    building = (info & 1u) != 0u;
    if (info >> 1u) key = 1u + 4u*instanceId + (masked.CommittedPrimitiveIndex() & 3u);
    return true;
}

bool TraceShadowAny(float3 origin, float3 dir, float maxDist)
{
    bool building;
    uint key;
    return QueryBlocker(origin,dir,maxDist,building,key);
}

#include "dxrradiance.hlsli"

#include "dxrlights.hlsli"


#include "dxrdirect.hlsli"

#include "dxrshading.hlsli"

#include "dxrfog.hlsli"

bool SameGlassTexel(float2 previous, float2 centre, uint2 size)
{
    const float2 delta = previous - centre;
    return InsidePreviousRaster(previous) &&
        SameGlassTexelAxis(delta.x,renderSize.x,size.x) && SameGlassTexelAxis(delta.y,renderSize.y,size.y);
}

float4 TraceStorefrontPixel(float2 samplePosition, uint2 texel, uint2 size, out float remoteDepth)
{
    remoteDepth=0.0;
    float nearest = 0.0;
    if (flags & FlagGlassCull)
    {
        const uint2 cell = min(uint2(samplePosition * float2(64, 36) / float2(renderSize)), uint2(63, 35));
        nearest = glassDepth[cell.y * 16u + cell.x / 4u][cell.x & 3u];
        if (nearest > storefrontRange + 1.0) return 0.0;
    }
    bool valid;
    const float4 nearPoint = UnprojectHomogeneous(samplePosition, 0.0);
    const float3 towardNear = RelativePosition(nearPoint, valid);
    if (!valid) return 0.0;

    const float3 eye = EyePosition();
    RayDesc viewRay;
    viewRay.Origin = eye;
    viewRay.TMin = length(towardNear);
    if (viewRay.TMin <= 1e-5) return 0.0;
    viewRay.Direction = towardNear / viewRay.TMin;
    viewRay.TMax = storefrontRange;

    const float depth = depthTex[int2(samplePosition)];
    if (ValidSceneDepth(depth))
    {
        // The near and opaque points share XY and W in clip space.
        const float4 delta = mul(clipToRelativeWorld, float4(0.0,0.0,depth,0.0));
        const float3 opaque = RelativePosition(nearPoint + delta, valid);
        if (valid)
            viewRay.TMax = min(viewRay.TMax, length(opaque) + 0.03);
    }
    if (viewRay.TMax <= viewRay.TMin || viewRay.TMax + 0.1 < nearest) return 0.0;
    CountEvent(3);

    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> receiver;
    receiver.TraceRayInline(paneScene, RAY_FLAG_NONE, StorefrontMask, viewRay);
    receiver.Proceed();
    if (receiver.CommittedStatus() != COMMITTED_TRIANGLE_HIT) return 0.0;

    const float3 relativePos = viewRay.Direction * receiver.CommittedRayT();
    const float depthGlass = dot(worldToClip[3].xyz, relativePos);
    // Visibility is traced every frame. Reuse just the reflected colour of distant,
    // stationary panes on alternating texels for at most one rendered frame.
    if (debugView != 7u && (flags & FlagReuseGlass) && depthGlass > 42.0 && ((texel.x ^ texel.y ^ frame) & 1u))
    {
        // The reflection target tracks the virtual hit beyond the plane.
        // Validate both its screen motion and the depth of the pane itself.
        const float remote = glassHitDistance[texel];
        [branch] if (remote > 0.0)
        {
            const float4 prev = mul(relativeWorldToPreviousClip, float4(relativePos + viewRay.Direction * remote, 1.0));
            const float2 oldPixel = PreviousUV(prev) * float2(renderSize);
            const float2 motion = oldPixel - (samplePosition - jitter);
            [branch] if (prev.w > 0.01 && dot(motion, motion) < 0.25 &&
                SameGlassTexel(oldPixel + previousJitter,samplePosition,size))
            {
                // A lateral move can shift the pane farther than the virtual
                // image. The in-place colour must still cover both positions.
                const float4 pane = mul(relativeWorldToPreviousClip,float4(relativePos,1.0));
                const float4 last = outputGlassReflection[texel];
                if (pane.w > 0.01 && abs(last.w - pane.w) < 0.08 && last.w > 0.0 &&
                    SameGlassTexel(PreviousRaster(pane),samplePosition,size))
                {
                    remoteDepth = remote;
                    return float4(last.rgb, depthGlass);
                }
            }
        }
    }
    const uint address = receiver.CommittedInstanceID() * MetaStride;
    const uint triangleIndex = instanceMeta.Load(address) + receiver.CommittedPrimitiveIndex();
    const float3 normal = TriangleNormal(triangleIndex, receiver.CommittedObjectToWorld3x4(), viewRay.Direction);
    RayDesc reflected;
    reflected.Origin = eye + (relativePos + normal * 0.03);
    reflected.Direction = reflect(viewRay.Direction, normal);
    reflected.TMin = 0.03;
    reflected.TMax = maxRayDistance;

    HitInfo hit;
    CountEvent(10);
    const bool solid = TraceMaterial(reflected, RAY_FLAG_CULL_BACK_FACING_TRIANGLES, false, hit, true);
    const float reach = solid ? hit.t : reflected.TMax;
    float emissionDistance;
    uint dynamicEmission;
    const float4 emission = ReflectionEmission(reflected,reach,emissionDistance,dynamicEmission,EmitterCoverOwner(hit),ThinPaneMask);
    if (debugView == 7u) return float4(emission.rgb, depthGlass);

    float3 light = 0.0;
    float confidence = 0.0;
    // An opaque source hides the background. Diagnostic views still
    // show the material or its lighting independently of the source.
    [branch] if (solid && (emission.a > 0.0 || debugView))
    {
        if (!debugView || debugView == 6u)
        {
            const float3 hitPos = reflected.Origin + reflected.Direction * hit.t + hit.paneOffset;
            // Match the local lighting of opaque facades.
            const float facadeStrength = FacadeLightingStrength(normal.z,glassRoughness);
            light = ShadeHit(hit, hitPos, eye, -reflected.Direction, glassRoughness * glassRoughness * hit.t * 0.06,
                true, confidence, 1.0, true, facadeStrength);
        }
        else light = InspectHit(hit, light);
    }
    // Keep pane depth on a sky miss so the host can replace its environment
    // completely. The sky already includes air along the open segment.
    [branch] if (!solid && !debugView && emission.a > 0.0)
    {
        const float3 sky = OpticalSky(reflected.Direction);
        const float outdoor = smoothstep(-0.2,0.0,reflected.Direction.z) * (1.0 - interiorFactor);
        light = lerp(min(sky,max(0.0,ambientColor * ambientScale)),sky,outdoor);
    }
    if (debugView && !solid && emissionDistance < 0.0) return 0.0;
    [branch] if (!debugView && HasReflectionEndpoint(solid,emissionDistance,emission.a,RadiancePeak(emission.rgb)))
    {
        float3 backgroundTint;
        const float3 foreground = PaneForeground(reflected,reach,ThinPaneMask,
            light,emission,emissionDistance,dynamicEmission,confidence,backgroundTint);
        const float4 air = ReflectedLayerAir(reflected,emissionDistance > 0.0 ? emissionDistance : hit.t,emission.a,!solid);
        light = ReflectionThroughAir(light * backgroundTint,foreground,air.a,air.rgb,!solid);
    }
    if (solid && !hit.dynamic && !dynamicEmission && emissionDistance<0.0) remoteDepth=hit.t;
    // Return the reflected part of the incident HDR light. The host
    // lights the ink and glass separately. Reused texels already carry
    // this response, and diagnostic colours must bypass it.
    if (!debugView || debugView == 6u)
    {
        const float cosine = saturate(-dot(viewRay.Direction, normal));
        const float fresnel = PaneFresnel(cosine, PaneOptics(address, false).y);
        light *= PaneSheetReflection(fresnel);
        // Preserve contrast between bright sources without a fixed HDR ceiling.
        light *= rsqrt(1.0 + 0.125 * max(RadiancePeak(light) - 1.0, 0.0));
    }
    return float4(light, depthGlass);
}

[numthreads(8, 8, 1)]
void TraceGlass(uint3 id : SV_DispatchThreadID)
{
    const uint2 size = max(renderSize / 2u, uint2(1u, 1u));
    if (any(id.xy >= size)) return;
    if (all(id.xy == 0u))
    {
        outputGlassReflection[id.xy] = float4(PackReflectionStamp(frame).rgb, -1.0);
        return;
    }
    const float2 samplePosition = (float2(id.xy) + 0.5) * float2(renderSize) / float2(size);
    float remoteDepth;
    outputGlassReflection[id.xy] = TraceStorefrontPixel(samplePosition,id.xy,size,remoteDepth);
    if (passOptions.w & StoreGlassDistance) glassHitDistance[id.xy] = remoteDepth;
}

#include "dxrshadow.hlsli"

float3 DiffuseDirection(float3 n, float2 sampleUV)
{
    const float3 t = normalize(cross(abs(n.z) < 0.95 ? float3(0,0,1) : float3(0,1,0), n));
    const float phi = sampleUV.x * 6.2831853;
    const float r2 = sampleUV.y;
    return sqrt(1.0 - r2) * n + sqrt(r2) * (t * cos(phi) + cross(n, t) * sin(phi));
}

static const uint FlagReservoirs = 1u << 30;
RWTexture3D<float4> fogOutput : register(u17);
Texture3D<float4> fogVolume : register(t20);
RWTexture2D<uint> reservoirs : register(u18);
RWTexture2D<uint> oldReservoirs : register(u19);

#include "dxrprobes.hlsli"

#if !defined(DXR_STAGE_LEVEL) || DXR_STAGE_LEVEL >= 1
#include "dxrclassify.hlsli"
#endif

#if !defined(DXR_STAGE_LEVEL) || DXR_STAGE_LEVEL >= 2
#include "dxrtrace.hlsli"
#endif

#if !defined(DXR_STAGE_LEVEL) || DXR_STAGE_LEVEL >= 3
#include "dxrreflectionfilter.hlsli"
#endif

#if !defined(DXR_STAGE_LEVEL) || DXR_STAGE_LEVEL >= 5
#include "dxrvolume.hlsli"
#endif

#if !defined(DXR_STAGE_LEVEL) || DXR_STAGE_LEVEL >= 6
#include "dxrlightinghistory.hlsli"

#include "dxrlocallights.hlsli"

#include "dxrgi.hlsli"

#include "dxrlighting.hlsli"
#endif

#if !defined(DXR_STAGE_LEVEL) || DXR_STAGE_LEVEL >= 7
#include "dxrwater.hlsli"
#endif

#if !defined(DXR_STAGE_LEVEL) || DXR_STAGE_LEVEL >= 8
#include "dxrresolve.hlsli"
#endif
