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
    float reach; float3 pad;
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
    uint4 tickerCells[256]; // three 32-bit run masks per light-grid cell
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
    uint sceneInstanceCount, fogMaskEnabled, fogHasLamp, fogCache;
    float3 fogPreviousEye; float fogPreviousSlices;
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
    uint4 sprayMotion[8];
    uint4 passOptions; // sharp reflection layer, fast lighting, light hierarchy, spray
    float4 lightNodes[256]; // min position / max power, max position / min inverse radius
    uint4 lightOrder[64];
    uint4 denseLightCells[2];
    uint4 foamRows[72];
    uint4 sprayTiles[64];
    uint billboardCount;
    float interiorFactor, dofFocus, dofStrength;
    float4 postFxGrade;  // x: desaturation, y: contrast, z: bloomScale, w: fadeAlpha
    float4 postFxScreen; // xyz: colorTint, w: vignetteStrength
    int2 waterGridOrigin;
    uint waterLevelCount, waterReserved;
    float4 waterLevels[4];
    uint4 waterCells[256];
    int2 detailWaterOrigin;
    uint detailLevelCount, detailReserved;
    float4 detailLevels[4];
    uint4 detailCells[256];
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
    float4 heightFog;
    uint4 secondaryDistant;
    uint4 hybridInfo; // features, one-based lights, refresh mask
    uint4 irradianceCells[1024];
    uint4 heightMasks[192];
    uint4 guideBands[256];
    float4 proposalNodes[16];
    uint4 proposalMasks[2];
    float4 sunTransforms[20];
    uint4 splitOptions; // dispatch mask, mirror and clearcoat slots per generation, jobs per batch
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
    uint giMode; // 0 disabled, 1 seed, 2 reuse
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
static const uint FlagProfile = 1u << 22;
static const uint FlagReuseGlass = 1u << 23;
static const uint FlagFastChecker = 2u;
static const uint FlagHistoryValid = 4u;
static const uint FlagEnhancedInputs = 65536u;
static const uint FlagHasSsrMask = 16u;
static const uint FlagHasGlassSceneColor = 64u;
static const uint FlagHasEmissive = 128u;
static const uint FlagAmbientOcclusion = 256u;
static const uint FlagSunShadows = 512u;
static const uint FlagProbes = 1u << 28;
static const uint FlagLocalShadows = 1024u;
static const uint FlagDiffuseGI = 2048u;
static const uint FlagEmissive = 4096u;
static const uint FlagAdaptive = 8192u;
static const uint FlagRoughRays = 16384u;
static const uint FlagHasDiffuse = 32768u;
static const uint LightFlagSpot = 1u;
static const uint LightFlagFill = 2u;
static const uint LightFlagVehicle = 4u;
// Geometry history W stores distance, -1 for sky, -2 for mixed emission or -(tag+1).
static const float TransientEmission = -2.0;
static const uint LightFlagEmergency = 16u;
static const uint LightFlagFixedSource = 512u;
static const uint LightFlagOccludeFill = 1024u;
static const uint LightFlagWrappedFill = 2048u;
static const uint LightFlagAsymmetricBeam = 4096u;
static const uint LightFlagWindow = 32u;
static const uint LightFlagOutdoorFill = 128u;
static const uint LightFlagDxrContact = 256u;
#include "dxrinstance.hlsli"
#include "dxrflags.hlsli"
static const uint WorldMask = 0x01u;
static const uint CameraMask = 0x20u; // DxrScene::CameraMask
static const uint StorefrontMask = 0x02u;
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
#ifdef DXR_RASTER
RWStructuredBuffer<uint> rasterCounts : register(u37);
// Above the largest possible pair of indirect command lists. The readback
// is fenced per slot and never controls visibility or cache validity.
static const uint GeometryHeader = 655376u;
// Separate from the two indirect argument lists and their draw counters.
// Four unconditional totals, then optional diagnostics. Keep in sync with
// FrameCounterOffset and FrameCounterWords in dxrraster.inl.
static const uint FrameCounterBase = GeometryHeader + 2u + 7u*512u;
void FrameEvent(uint id)
{
    // One id per call site so that all participating lanes agree.
    uint n = WaveActiveCountBits(true);
    if (WaveIsFirstLane()) InterlockedAdd(rasterCounts[FrameCounterBase+id],n);
}
void ProfileEvent(uint id)
{
    [branch] if (hybridInfo.x & HybridCensus) FrameEvent(id);
}
// Per-slot rows live after the aggregate counters. No indices cross frames.
void LightSample(uint id, uint metric)
{
    [branch] if ((hybridInfo.x & HybridCensus) && id < lightCount)
    {
        uint address = FrameCounterBase + 112u + id*8u + metric;
        if (WaveActiveAllEqual(address))
        {
            uint count = WaveActiveCountBits(true);
            if (WaveIsFirstLane()) InterlockedAdd(rasterCounts[address],count);
        }
        else InterlockedAdd(rasterCounts[address],1u);
    }
}
void SamplingEvent(uint id) { ProfileEvent(112u+256u*8u+ProfileGroupWords+id); }
void ReportGeometry(uint offset,uint kind)
{
    uint bit=(offset*2654435761u)>>18u;
    InterlockedOr(rasterCounts[GeometryHeader+1u+kind*512u+bit/32u],1u<<(bit%32u));
}
#else
void LightSample(uint id, uint metric) {}
void SamplingEvent(uint id) {}
#endif
ByteAddressBuffer surfaceUvs : register(t7);
ByteAddressBuffer texturePool : register(t8);
SamplerState anisoSampler : register(s1);
SamplerState linearSampler : register(s2);
Texture2D<float4> bindlessTextures[8192] : register(t0, space1);
Texture2D<float4> ssrTrace : register(t9);
Texture2D<float4> glassSceneColor : register(t10);
Texture2D<float4> gbufferDiffuse : register(t11);
Texture2D<float2> receiverMotion : register(t12);
Texture2D<float> receiverReactive : register(t13);
Texture2D<float4> waterGuide : register(t14);
Texture2D<float4> environmentMap : register(t16);
Texture2D<float> materialId : register(t15); // null SRV reads as category zero
Texture3D<float4> cloudBaseVol : register(t24);
Texture3D<float4> cloudDetailVol : register(t25);
Texture2D<float4> skyCloudLut : register(t26);
Texture2D<float4> skyTransmittanceLut : register(t27);

// Trace and Fill use the output as scratch, then Filter overwrites it after Temporal.
RWTexture2D<float4> outputReflection : register(u0);
RWTexture2D<float4> reflectionGuide : register(u1);
RWTexture2D<float4> reflectionHistoryA : register(u2);
RWTexture2D<float4> reflectionHistoryB : register(u3);
RWTexture2D<float4> reflectionGeometryA : register(u4);
RWTexture2D<float4> reflectionGeometryB : register(u5);
RWTexture2D<uint> radianceCache : register(u6);
RWTexture2D<float4> outputGlassReflection : register(u7);
RWTexture2D<uint> mirrorLayer : register(u27);
RWTexture2D<float> glassHitDistance : register(u26);
// xyz is previous minus current hit position. Negative w marks an untraced checker/2x2/4x4 pixel.
RWTexture2D<float4> reflectionMotion : register(u8);

// Header: occupied tiles, SSR skips, reflection, glass, indirect, shadow rays,
// cache hits and probes, emissive rays, eligible pixels, storefront reflections,
// water samples, reflected rays, sun tests, refracted rays and bottom hits,
// reservoir candidates, unmatched candidates, merged samples, reordered merges,
// triangle rays, lit triangle proposals, bounds rays and lit bounds proposals.
// Fresh GI paths, compatible candidates and verified reuse.
// Environment candidates, sky skips, facade skips, shortened rays, fallbacks.
// The final counter counts occupied water tiles even without profiling.
// Reflected fog lookups, accepted lookups, fresh reservoirs, successful merges.
// Secondary shadow segments in the grid and verified opaque blockers.
#define WATER_TILE_COUNT 52
// View 7 only. Four channel masks and one peak/pixel per channel for each car.
#define LENS_START 64
#define LENS_WORDS 19
#define WORK_LIST_HEADER (LENS_START + 64 * LENS_WORDS)
RWStructuredBuffer<uint> workList : register(u11);
RWStructuredBuffer<uint> dispatchArgs : register(u12);

void CountEvent(uint index)
{
    if (flags & FlagProfile)
    {
        const uint lanes = WaveActiveCountBits(true);
        if (WaveIsFirstLane()) InterlockedAdd(workList[index], lanes);
    }
}

uint Hash(uint value)
{
    value ^= value >> 16;
    value *= 0x7feb352du;
    value ^= value >> 15;
    value *= 0x846ca68bu;
    value ^= value >> 16;
    return value;
}

float Random(inout uint state)
{
    state = Hash(state);
    return (state >> 8) * (1.0 / 16777216.0);
}

// Fixed-point rotations keep subpixel precision over the full frame counter.
// Distinct increments per vertex avoid locking successive scatter directions
// together. The first pair is R2, followed by fractional roots of 2,3,5,7.
float2 DiffuseSample(uint key, uint vertex = 0u)
{
    uint2 stepBits = vertex == 0u ? uint2(0xc13fa9a9u,0x91e10da7u) :
        (vertex == 1u ? uint2(0x6a09e669u,0xbb67ae87u) : uint2(0x3c6ef373u,0xa54ff53bu));
    uint2 shift = uint2(Hash(key),Hash(key^0x2d61abcdu));
    uint2 bits = shift + frame*stepBits;
    return (float2(bits>>9u)+0.5)*(1.0/8388608.0);
}

float RadiancePeak(float3 rgb)
{
    return max(rgb.r, max(rgb.g, rgb.b));
}

// Reversible HDR <-> [0, 1] compression for the 6:6:6 radiance cache (symmetric channels avoid green tint on whites)
float3 PackCacheHdr(float3 linearRgb)
{
    const float3 c = max(linearRgb, 0.0);
    const float peak = RadiancePeak(c);
    if (peak <= 1e-6) return 0.0;
    const float mapped = peak / (peak + 1.0);
    return sqrt(saturate(c * (mapped / peak)));
}

float3 UnpackCacheHdr(float3 encoded)
{
    const float3 c = saturate(encoded);
    const float3 sq = c * c;
    const float peak = RadiancePeak(sq);
    if (peak <= 1e-6) return 0.0;
    const float linearPeak = peak / max(1.0 - peak, 0.004);
    return sq * (linearPeak / peak);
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

// World axes, origin at the current eye. Adding and subtracting the eye before
// normalizing a near-plane vector quantizes the direction of distant glass rays.
float3 UnprojectRelative(float2 samplePosition, float z, out bool valid)
{
    const float2 shifted = samplePosition - jitter;
    const float2 ndc = float2(shifted.x * (2.0 / float(renderSize.x)) - 1.0, 1.0 - shifted.y * (2.0 / float(renderSize.y)));
    const float4 relative = mul(clipToRelativeWorld, float4(ndc, z, 1.0));
    valid = abs(relative.w) > 1e-8 && all(isfinite(relative));
    return valid ? relative.xyz / relative.w : 0.0;
}

float3 RelativeWorldAt(int2 pixel, out bool valid)
{
    pixel = clamp(pixel, int2(0, 0), int2(renderSize) - 1);
    const float z = depthTex[pixel];
    valid = z > 0.0 && z < 0.99999;
    if (!valid) return 0.0;
    return UnprojectRelative(float2(pixel) + 0.5, z, valid);
}

float ReceiverRoughness(float4 spec, float3 worldNormal, out bool reflective)
{
    // Match SSR.fx::SSRSurfaceWeight exactly: SSR_PS multiplies the final reflection (SSR + DXR) by surfaceWeight,
    // which is 0 when min(spec.r, spec.b) == 0, when dry and gloss <= glossCutoff (0.50), or when wet and
    // (worldNormal.z <= 0.75 || gloss <= 0.20). Skipping those pixels avoids tracing rays that are discarded anyway.
    if (min(spec.r, spec.b) < (0.5 / 255.0))
    {
        reflective = false;
        return 0.95;
    }
    float gloss = spec.g;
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
    return !IsAnchor(coord) && roughness >= fullRoughness;
}

bool IsCheckerSkipped(uint2 coord, float roughness)
{
    if ((flags & FlagFastChecker) == 0u || IsAnchor(coord)) return false;
    if (((coord.x ^ coord.y ^ frame) & 1u) == 0u) return false;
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


// The host hemisphere contains both depth-tested geometry and sky. Only use
// sky here: the reflected ray has already resolved visibility at its origin.
bool EnvironmentSky(float3 dir, out float3 sky)
{
    sky = 0.0;
    if ((qualityFlags & 536870912u) || environmentOrigin.w <= 0.0 || dir.z <= 0.0) return false;
    // Reject the whole footprint at a building edge or on an empty map.
    uint width, height;
    environmentMap.GetDimensions(width,height);
    float2 uv = 0.5 + float2(dot(dir.xy,environmentBasis.xy),dot(dir.xy,environmentBasis.zw)) *
        (0.5/(1.0+dir.z));
    float2 p = uv * float2(width,height) - 0.5;
    if (!all(p >= 0.0) || !all(p+1.0 < float2(width,height))) return false;
    int2 at = int2(p);
    float4 a = environmentMap[at], b = environmentMap[at+int2(1,0)];
    float4 c = environmentMap[at+int2(0,1)], d = environmentMap[at+1];
    if (any(float4(a.w,b.w,c.w,d.w) != -1.0)) return false;
    float2 f = frac(p);
    sky = lerp(lerp(a.rgb,b.rgb,f.x),lerp(c.rgb,d.rgb,f.x),f.y);
    if (!all(isfinite(sky)) || RadiancePeak(sky) <= 0.0001) return false;
    sky = max(sky,0.0);
    return true;
}

// Reproject a direction at infinity, without the reflected ray's translation.
// A foreground silhouette must never imprint itself onto a distant reflection.
bool CameraSkyDirection(float3 dir, out float3 sky)
{
    sky = 0.0;
    if (!(giMode & RasterBackground)) return false;
    float4 clip = mul(worldToClip,float4(dir,0.0));
    if (clip.w <= 0.0001) return false;
    float2 texel = (clip.xy/clip.w*float2(0.5,-0.5)+0.5)*float2(renderSize)+jitter-0.5;
    if (!all(texel >= 0.0) || !all(texel+1.0 < float2(renderSize))) return false;
    uint2 at = uint2(texel);
    uint2 dx = uint2(1,0), dy = uint2(0,1);
    float4 z = float4(depthTex[at],depthTex[at+dx],depthTex[at+dy],depthTex[at+1u]);
    if (!all(z >= 0.99999)) return false;
    float2 f = frac(texel);
    sky = lerp(lerp(sceneColor[at].rgb,sceneColor[at+dx].rgb,f.x),
               lerp(sceneColor[at+dy].rgb,sceneColor[at+1u].rgb,f.x),f.y);
    return all(isfinite(sky));
}

// Source 1 is the current camera, 2 the depth-tagged hemisphere, 0 a miss.
// Probe updates can run concurrently with the procedural LUT writer.
uint HostSky(float3 dir, out float3 sky)
{
    sky = 0.0;
    if (!(giMode & RasterIndependent) || dir.z <= 0.0) return 0u;
    if (CameraSkyDirection(dir,sky))
    {
        sky = clamp(sky,0.0,65504.0);
        return 1u;
    }
    return EnvironmentSky(dir,sky) ? 2u : 0u;
}

float3 SkyRadiance(float3 dir, out uint sourceKind)
{
    float3 host;
    sourceKind = HostSky(dir,host);
    if (sourceKind) return host;
    if ((giMode & RasterClouds) && dir.z > 0.005)
    {
        float u = atan2(dir.y, dir.x) * (1.0 / 6.28318530718) + 0.5;
        float v = clamp(sqrt(saturate(dir.z)), 0.5 / 128.0, 1.0 - 0.5 / 128.0);
        return max(skyCloudLut.SampleLevel(linearSampler, float2(u, v), 0.0).rgb, 0.0);
    }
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
        sky += sunColor * sunIntensity * (disc * 6.0 + halo);
    }
    return max(sky, 0.0);
}

float3 SkyRadiance(float3 dir)
{
    uint sourceKind;
    return SkyRadiance(dir,sourceKind);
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
    bool dry;
    bool checkedShelter;
    bool foliage;
    bool textured;
    uint diffuseSlot;
    uint meshKey;
    uint detailCode;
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

float3 DecodeSrgb(float3 value)
{
    const float3 decoded = pow((value + 0.055) / 1.055, 2.4);
    return lerp(decoded, value / 12.92, step(value, 0.04045));
}

float2 UnpackHalf2(uint packed)
{
    return float2(f16tof32(packed & 0xffffu), f16tof32(packed >> 16));
}

// Bit 31 of the UV0 word offset selects UNORM16x2. All remaining
// streams, including auxiliary UVs, keep their own encodings.
uint UVWords(uint base)
{
    return base & 0x7fffffffu;
}

float2 SurfaceUV(uint base, uint tri, float3 weights)
{
    uint3 uv = surfaceUvs.Load3(UVWords(base)*4u + tri*12u);
    if (base & 0x80000000u)
        return float2(dot(float3(uv & 65535u),weights),dot(float3(uv >> 16u),weights))*(1.0/65535.0);
    return UnpackHalf2(uv.x)*weights.x + UnpackHalf2(uv.y)*weights.y + UnpackHalf2(uv.z)*weights.z;
}

float4 SampleTextureRGBALod(uint slot, float2 uv, float lod)
{
    const uint4 info = texturePool.Load4((slot - 1u) * 16u);
    if (info.y == 0u || info.z == 0u)
        return float4(0.24, 0.24, 0.25, 0.0);
    if ((info.w & (1u << 16u)) != 0u)
    {
        uint idx = (info.w >> 17u) & 8191u;
        float4 s = bindlessTextures[NonUniformResourceIndex(idx)].SampleLevel(linearSampler, uv, lod);
        if ((info.w & 1u) != 0u)
            s.rgb = DecodeSrgb(s.rgb);
        return s;
    }
    // A legacy linear pool has only level zero. Expand the four taps over
    // the cone footprint without reading beyond the slot's base image.
    const int2 extent = int2(info.yz);
    const int stepSize = int(1u << uint(clamp(floor(lod),0.0,10.0)));
    const float2 texel = frac(uv) * float2(extent) - 0.5;
    const int2 corner = int2(floor(texel));
    const float2 weight = stepSize == 1 ? frac(texel) : float2(0.5,0.5);
    int2 spread = min(stepSize/2,extent-1);
    const int2 a = int2(uint2(corner-spread+extent*2)%uint2(extent));
    const int2 b = int2(uint2(corner+1+spread)%uint2(extent));
    const int2 coords[4] = { a, int2(b.x, a.y), int2(a.x, b.y), b };
    float4 c[4];
    [unroll]
    for (uint k = 0; k < 4; ++k)
    {
        const uint packed = texturePool.Load(info.x + 4u * (uint(coords[k].x) + info.y * uint(coords[k].y)));
        float3 rgb = float3(packed & 255u, (packed >> 8) & 255u, (packed >> 16) & 255u) * (1.0 / 255.0);
        if ((info.w & 1u) != 0u)
            rgb = DecodeSrgb(rgb);
        c[k] = float4(rgb, float(packed >> 24) / 255.0);
    }
    return lerp(lerp(c[0], c[1], weight.x), lerp(c[2], c[3], weight.x), weight.y);
}

float4 SampleTextureRGBA(uint slot, float2 uv)
{
    return SampleTextureRGBALod(slot, uv, 0.0);
}

// Four independent wrapping A8R8G8B8 mip chains after the opacity table.
// The UV repeat matches s13 in the deferred world shaders.
float4 DetailLevel(uint id, float2 uv, uint level)
{
    uint side = 256u >> level;
    uint start = 8192u*8u + (id-1u)*87296u + (65536u - side*side)*4u/3u;
    float2 coord = frac(uv * 4.0) * side - 0.5;
    uint2 a = uint2(int2(floor(coord))) & (side-1u);
    uint2 b = (a+1u) & (side-1u);
    float2 w = frac(coord);
    uint4 indices = uint4(a.x,b.x,a.x,b.x) + side*uint4(a.y,a.y,b.y,b.y);
    float4 values[4];
    [unroll] for (uint j = 0; j < 4; ++j)
    {
        uint p = texturePool.Load(4u*(start+indices[j]));
        values[j] = float4((p>>16)&255u,(p>>8)&255u,p&255u,p>>24) / 255.0 - 0.5;
    }
    return lerp(lerp(values[0],values[1],w.x),lerp(values[2],values[3],w.x),w.y);
}

float4 SurfaceDetail(uint id, float2 uv, float distanceToEye, float4 gradients)
{
    if (!any(gradients != 0.0))
        return DetailLevel(id,uv,min(4u,(uint)floor(log2(max(1.0,distanceToEye*0.6)))));
    // Four repeats of a 256 texel tile. Filter along the projected major
    // axis without discarding the transverse slope at grazing incidence.
    float2 axis = gradients.xy;
    float major = length(axis), minor = length(gradients.zw);
    float lod = clamp(log2(max(1.0,1024.0*max(minor,0.5*major))),0.0,4.0);
    uint level = uint(lod);
    // Nearly isotropic footprints need only one bilinear sample per mip.
    [branch] if (major-minor < max(0.25/1024.0,0.12*minor))
    {
        float4 centre = DetailLevel(id,uv,level);
        if (level == 4u || lod == 0.0) return centre;
        return lerp(centre,DetailLevel(id,uv,level+1u),frac(lod));
    }
    float2 delta = axis * (0.25*saturate((major-minor)*1024.0));
    float4 a = DetailLevel(id,uv-delta,level) + DetailLevel(id,uv+delta,level);
    if (level == 4u || lod == 0.0) return 0.5*a;
    float4 b = DetailLevel(id,uv-delta,level+1u) + DetailLevel(id,uv+delta,level+1u);
    return 0.5*lerp(a,b,frac(lod));
}

float3 SampleTexturePool(uint slot, float2 uv)
{
    return SampleTextureRGBA(slot, uv).rgb;
}

float SampleTextureAlpha(uint slot, float2 uv)
{
    const uint4 info = texturePool.Load4((slot - 1u) * 16u);
    if (info.y == 0u || info.z == 0u)
        return 1.0;
    if ((info.w & (1u << 16u)) != 0u)
    {
        uint idx = (info.w >> 17u) & 8191u;
        return bindlessTextures[NonUniformResourceIndex(idx)].SampleLevel(linearSampler, uv, 0.0).a;
    }
    const uint2 extent = info.yz;
    const uint2 coord = min(uint2(frac(uv) * float2(extent)), extent - 1u);
    const uint packed = texturePool.Load(info.x + 4u * (coord.x + extent.x * coord.y));
    return float((packed >> 24) & 255u) * (1.0 / 255.0);
}

// Emissive materials reserve the upper half of materialSlots for the draw index.
// Missing or ambiguous draws keep their original UVs and material multiplier.
float2 EmissionUV(uint slots, float2 uv, inout float strength, out bool animated, out float uvArea)
{
    animated = false;
    uvArea = 1.0;
    const uint draw = slots >> 16;
    if (draw == 0u || draw > 512u) return uv;
    const float4 v = emissionRows[2u * draw - 1u];
    const uint index = draw - 1u;
    animated = (signChanges[index >> 7u][(index >> 5u) & 3u] & (1u << (index & 31u))) != 0u;
    if (v.w == 0.0) return uv;
    const float4 u = emissionRows[2u * draw - 2u];
    strength = u.w;
    // Translation scrolls an image without changing its footprint.
    uvArea = abs(u.x*v.y - u.y*v.x);
    return float2(dot(u.xyz, float3(uv, 1.0)), dot(v.xyz, float3(uv, 1.0)));
}

// Complementary stochastic coverage. All siblings and their parent see
// the same random variable for a given world ray, independent of hit order.
bool KeepLod(uint surface, float3 direction)
{
    if (!(surface & 1024u)) return true;
    uint3 bits = asuint(direction);
    uint temporal = (flags & FlagHistoryValid) ? (frame*131u) : 0u;
    uint seed = Hash(bits.x ^ Hash(bits.y) ^ Hash(bits.z) ^ (surface >> 24u) ^ temporal);
    bool detail = (seed % 255u) < ((surface >> 16u) & 255u);
    return (surface & 512u) ? !detail : detail;
}

float PixelCone();
float MaterialLod(uint slot, float footprint);
bool AcceptCandidateAlpha(uint instanceId, uint primitiveId, float2 bary, float3 direction, float rayT = 0.0)
{
    const uint4 meta = instanceMeta.Load4(instanceId * MetaStride);
    const uint diffuseSlot = meta.z;
    uint surfaceBits = instanceMeta.Load(instanceId * MetaStride + MetaSurface);
    if (!KeepLod(surfaceBits,direction)) return false;
    if (diffuseSlot == 0u || (surfaceBits & 2u))
        return true;
    // A solid fixture can also have an additive pass. Its glow mask must
    // not cut holes into the underlying housing for world and shadow rays.
    if (((meta.y >> 24) & 96u) == 32u && (instanceMeta.Load(instanceId * MetaStride + MetaMaterialSlots) & 0x8000u))
        return true;
    const uint baseUV = instanceMeta.Load(instanceId * MetaStride + MetaUvOffset);
    float2 uv = SurfaceUV(baseUV,primitiveId,float3(1.0-bary.x-bary.y,bary));
    if ((meta.y >> 24) & 32u)
    {
        bool animated;
        float unused = 0.0;
        float unusedArea;
        uv = EmissionUV(instanceMeta.Load(instanceId * MetaStride + MetaMaterialSlots), uv, unused, animated, unusedArea);
    }
    uint family = instanceMeta.Load(instanceId * MetaStride + MetaExtraFlags);
    // A base-level opacity cell cannot classify filtered strand coverage.
    if (!(family & 16384u) || !(giMode & RasterIndependent) || rayT <= 0.0)
    {
        uint2 cell = min(uint2(frac(uv)*8.0),7u);
        uint packedMap = texturePool.Load(8192u*16u + (diffuseSlot-1u)*16u + (cell.y>>1u)*4u);
        uint opacityState = (packedMap >> (2u*(cell.x+8u*(cell.y&1u)))) & 3u;
        if (opacityState==1u) return false;
        if (opacityState==2u) return true;
    }
    float baseCutoff = cutoutDefault > 0.0 ? cutoutDefault : 0.5;
    // Filter sub-texel coverage for cards. Use the same threshold for all rays
    // through one texel in a frame, then rotate it for temporal accumulation.
    if (family & (1024u | 16384u | 32768u | 65536u))
    {
        float cutoff = (family & 65536u) ? cutoutReference.w : (family & 16384u) ? cutoutReference.y :
            (family & 32768u) ? cutoutReference.z : cutoutReference.x;
        if (cutoff <= 0.0) cutoff = baseCutoff;
        float lod = 0.0;
        if ((giMode & RasterIndependent) && rayT > 0.0)
        {
            float density = asfloat(surfaceUvs.Load((UVWords(baseUV)-1u-primitiveId)*4u));
            lod = MaterialLod(diffuseSlot,rayT*PixelCone()*density);
        }
        float coverage = SampleTextureRGBALod(diffuseSlot,uv,lod).a;
        // A moving strand has no stable history behind it. Keep the filtered
        // coverage test fixed across frames and across adjacent triangles.
        if (family & 16384u)
            return coverage >= lerp(cutoff,strandMinified > 0.0 ? strandMinified : cutoff,saturate(lod*0.5));
        if (cutoutJitter > 0.0 && ((flags & FlagHistoryValid) || (giMode & RasterHistoryValid)) && !(family & 32768u))
        {
            uint2 texel = uint2(frac(uv) * 256.0);
            uint seed = Hash(texel.x + texel.y*256u + primitiveId*65537u + frame*131u);
            float threshold = (float(seed & 255u)+0.5)/256.0;
            cutoff = lerp(cutoff+(threshold-0.5)*cutoutJitter,threshold,saturate(lod));
        }
        return coverage >= cutoff;
    }
    return SampleTextureAlpha(diffuseSlot, uv) >= baseCutoff;
}

float4 UnpackRgba8(uint color)
{
    return float4(color & 255u, (color >> 8) & 255u, (color >> 16) & 255u, (color >> 24) & 255u) * (1.0 / 255.0);
}

float3 LimitRadiance(float3 c, float limit)
{
    const float peak = RadiancePeak(c);
    return peak > limit ? c * (limit / peak) : c;
}

float3 ControlledVertex(uint rgba, uint base)
{
    const uint channel = rgba >> 24u;
    if (channel >= 15u) return 0.0;
    return UnpackRgba8(rgba).rgb * dimmers[base + (channel >> 2u)][channel & 3u];
}

// Distance-only queries retain alpha testing. Neither AO nor emissive occlusion
// needs material maps, geometric normals or previous transforms after the hit.
bool TraceDistance(RayDesc ray, out float distanceHit, bool staticOnly = false)
{
    RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    q.TraceRayInline(scene, RAY_FLAG_NONE, WorldMask, ray);
    while (q.Proceed())
    {
        if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE &&
            ((!(giMode & RasterIndependent) && q.CandidateTriangleRayT() > 25.0) ||
                AcceptCandidateAlpha(q.CandidateInstanceID(), q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), q.WorldRayDirection(),q.CandidateTriangleRayT())))
            q.CommitNonOpaqueTriangleHit();
    }
    distanceHit = -1.0;
    if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT) return false;
    if (staticOnly && !(instanceMeta.Load(q.CommittedInstanceID()*MetaStride + MetaBlockerInfo) & 1u)) return false;
    distanceHit = q.CommittedRayT();
    return true;
}

// Tags fit exactly in half precision. Zero is static, one is ambiguous.
// Record dark lenses too, before any rejection on brightness or phase.
static const uint FirstControlTag = 2u;
static const uint SirenTag = 2047u; // exact in FP16, never reuse the previous flash
static const uint FirstBandTag = 1025u;
static const uint FirstLampTag = FirstBandTag + 16u * 32u; // band, revision and on/off state
uint MergeEmissionTag(uint prior, uint tag)
{
    return prior == 0u || prior == tag ? tag : 1u;
}

// Forward emissive materials are blended over the solid scene and never block a reflection or a shadow ray.
// Night materials and strong neon signs use SRCALPHA/ONE; ordinary emissive materials use SRCALPHA/INVSRCALPHA.
// Return reflected emissive colour and the fraction of the solid behind it that remains visible.
uint OccupiedColumn(uint2 cell, uint kind)
{
    uint i = kind * 256u + cell.y * 16u + cell.x;
    return visibilityColumns[i >> 2u][i & 3u];
}

// Test the entire swept box of a short segment. Longer or uncertain
// segments keep the hardware path without truncating their range.
bool EmptySegment(RayDesc ray, uint kind)
{
    CountEvent(36u + 2u * kind);
    if (uncertainBounds & (1u << kind)) return false;
    // No geometry of this kind anywhere, including beyond the grid.
    if (!(uncertainBounds & (256u << kind)))
    {
        CountEvent(37u + 2u * kind);
        return true;
    }
    float3 a = (ray.Origin - visibilityOrigin) * float3(0.0625,0.0625,0.25);
    float3 axis = ray.Direction * float3(0.0625,0.0625,0.25);
    float3 b = a + axis * ray.TMax;
    a += axis * ray.TMin;
    if (any(min(a,b) < 0.0) || any(max(a,b) >= float3(16,16,32))) return false;
    uint3 lo = uint3(min(a,b)), hi = uint3(max(a,b));
    if (any(hi.xy - lo.xy > 1u)) return false;
    uint mask = (0xffffffffu << lo.z) & (0xffffffffu >> (31u-hi.z));
    uint occupiedBits = OccupiedColumn(lo.xy,kind) | OccupiedColumn(hi.xy,kind);
    if (all(lo.xy != hi.xy))
        occupiedBits |= OccupiedColumn(uint2(lo.x,hi.y),kind) | OccupiedColumn(uint2(hi.x,lo.y),kind);
    if (occupiedBits & mask) return false;
    CountEvent(37u + 2u * kind);
    return true;
}

float3 BetweenEmitters(RayDesc ray, float nearT, float farT, uint mask);

float3 TransformSurfaceNormal(float3x4 transform, float3 local);

// Each transparent layer can have its own UV tiling and animation. The
// transformed unit normal has the triangle's world/object area ratio as
// its length. Project that area onto the plane perpendicular to the ray.
float EmissionLod(uint slot, uint normalBase, uint uvBase, uint tri, float3x4 transform,
    float3 direction, float distanceToLayer, float uvArea)
{
    if (uvBase <= tri || uvArea <= 0.0) return 0.0;
    float density = asfloat(surfaceUvs.Load((uvBase-1u-tri)*4u));
    float3 local = UnpackOctUint(surfaceNormals.Load((normalBase+tri)*4u));
    float3 areaNormal = TransformSurfaceNormal(transform,local);
    float projected = max(abs(dot(areaNormal,direction)),0.15*length(areaNormal));
    float footprint = distanceToLayer*PixelCone()*density*sqrt(uvArea/max(1e-6,projected));
    return MaterialLod(slot,footprint);
}

struct EmissionHits
{
    float depths[4];
    float4 layers[4]; // premultiplied colour, remaining transmission
    uint count;
};

EmissionHits GatherEmission(RayDesc ray, float solidDistance, out uint animatedHit,
    bool lighting, uint coverOwner, bool mainReflection)
{
    animatedHit = 0u;
    EmissionHits hits = (EmissionHits)0;
    if ((flags & FlagHasEmissive) == 0u) return hits;
    // Retain the placement tolerance for ordinary sign overlays.
    ray.TMax = min(ray.TMax, solidDistance + (coverOwner ? 0.16 : 0.03));
    if (ray.TMax <= ray.TMin) return hits;
    if (EmptySegment(ray,1u)) return hits;
    RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> query;
    CountEvent(8);
    query.TraceRayInline(emitterScene, RAY_FLAG_NONE, EmissiveMask, ray);
    // Ray-query candidates arrive in traversal order. Keep the four closest layers and composite them front to back
    // so an opaque sign in front of another sign does not double their brightness.
    while (query.Proceed())
    {
        if (query.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE)
            continue;
        const float t = query.CandidateTriangleRayT();
        if (hits.count == 4u)
        {
            if (t >= hits.depths[3]) continue;
        }
        const uint4 meta = instanceMeta.Load4(query.CandidateInstanceID() * MetaStride);
        const uint family = instanceMeta.Load(query.CandidateInstanceID()*MetaStride + MetaExtraFlags);
        const bool controlledEmitter = (family & 8192u) != 0u;
        const uint lensRow = (family >> 24u) - 1u;
        const bool inspect = mainReflection && controlledEmitter && lensRow < 64u && debugView == 7u && (flags & FlagProfile);
        const uint report = LENS_START + lensRow * LENS_WORDS;
        uint channelMask = 0u;
        if (inspect)
        {
            const uint colors = instanceMeta.Load(query.CandidateInstanceID() * MetaStride + MetaColorOffset);
            const uint3 channels = colors ? surfaceUvs.Load3(colors * 4u + query.CandidatePrimitiveIndex() * 12u) >> 24u : uint3(15,15,15);
            channelMask = (1u << min(channels.x,15u)) | (1u << min(channels.y,15u)) | (1u << min(channels.z,15u));
            InterlockedOr(workList[report], channelMask);
        }
        const uint4 offsets = instanceMeta.Load4(query.CandidateInstanceID() * MetaStride + MetaUvOffset);
        const uint materialFlags = meta.y >> 24;
        const uint bandId = offsets.w & 0x1fffu;
        const bool banded = (materialFlags & 64u) && bandId && bandId <= emissionBandCount;
        const bool solidBand = banded && (offsets.w & 0x2000u);
        if ((!solidBand && meta.z == 0u) || !KeepLod(instanceMeta.Load(query.CandidateInstanceID()*MetaStride + MetaSurface),ray.Direction))
            continue;
        // The emitter and world structures may share a coplanar surface.
        // The sign tolerance alone would leak light through thin occluders.
        if (t > solidDistance + (controlledEmitter ? 0.001 : 0.03) &&
            (!controlledEmitter || !(materialFlags & 4u) || !coverOwner ||
             instanceMeta.Load(query.CandidateInstanceID() * MetaStride + MetaDamage) != coverOwner)) continue;
        if (inspect) InterlockedOr(workList[report + 1u], channelMask);
        float strength = asfloat(meta.w);
        const uint tri = query.CandidatePrimitiveIndex();
        const float2 bary = query.CandidateTriangleBarycentrics();
        const float3 weights = float3(1.0 - bary.x - bary.y, bary.x, bary.y);
        const bool additive = (materialFlags & 128u) != 0u || (offsets.w & 0x8000u) != 0u;
        uint base = 0u;
        if (controlledEmitter)
        {
            const uint table = family >> 24u;
            if (table == 0u || table > 64u) continue;
            base = (table - 1u) * 4u;
            // One control table can drive several materials with individual gains.
            if (strength < 0.0) strength = dimmers[base + 3u].w;
            if (strength <= 0.0) { animatedHit = 1u; continue; }
        }
        const uint3 color = offsets.y ? surfaceUvs.Load3(offsets.y * 4u + tri * 12u) : uint3(0xffffffffu, 0xffffffffu, 0xffffffffu);
        float4 vertex = UnpackRgba8(color.x) * weights.x + UnpackRgba8(color.y) * weights.y + UnpackRgba8(color.z) * weights.z;
        if (controlledEmitter)
        {
            // Apply channel gain per vertex before interpolation. Vertex
            // alpha carries the channel index and does not attenuate emission.
            const uint channel = color.x >> 24u;
            const bool singleChannel = channel < 15u && all((color.yz >> 24u) == channel);
            animatedHit = MergeEmissionTag(animatedHit, singleChannel ? FirstControlTag + base * 4u + channel : 1u);
            if (singleChannel)
                vertex.rgb *= dimmers[base + (channel >> 2u)][channel & 3u];
            else
                vertex.rgb = ControlledVertex(color.x, base) * weights.x +
                             ControlledVertex(color.y, base) * weights.y +
                             ControlledVertex(color.z, base) * weights.z;
            // Black additive layers cannot obscure anything. Retain the
            // texture alpha of non-additive layers even when unlit.
            if (additive && !any(vertex.rgb > 0.0)) continue;
            if (inspect) InterlockedOr(workList[report + 2u], channelMask);
        }
        float2 coord = SurfaceUV(offsets.x,tri,weights);
        float uvArea = 1.0;
        if (!controlledEmitter && !solidBand)
        {
            bool animated;
            coord = EmissionUV(offsets.w, coord, strength, animated, uvArea);
            if (animated) animatedHit = 1u;
        }
        if (materialFlags & 128u)
        {
            if (nightChanged) animatedHit = 1u;
            strength *= nightEmission;
        }
        if (strength <= 0.0) continue;
        float3 bandColour = 1.0;
        if (banded)
        {
            EmissionBand band = emissionBands[bandId-1u];
            float2 centre = SurfaceUV(offsets.x,tri,float3(1,1,1)/3.0);
            float at = dot(centre,band.axis);
            bool enabled = at >= band.lower && at < band.upper;
            uint tag = FirstBandTag + (bandId-1u)*32u + (band.revision & 15u)*2u + uint(enabled);
            animatedHit = MergeEmissionTag(animatedHit,tag);
            if (!enabled) continue;
            bandColour = band.solidColour;
        }
        // Sample colour and coverage at the same mip before compositing.
        // Leave discrete bands and individually controlled apertures intact.
        const bool unscaled = (offsets.w & 0xc000u) == 0xc000u;
        float4 texel;
        if (solidBand) texel = float4(bandColour, 1.0);
        else
        {
            float lod = 0.0;
            if (!controlledEmitter && !banded)
                lod = EmissionLod(meta.z,meta.x,UVWords(offsets.x),tri,query.CandidateObjectToWorld3x4(),ray.Direction,t,uvArea);
            texel = SampleTextureRGBALod(meta.z,coord,lod);
        }
        // Controlled emitters use texture coverage exclusively.
        const float alpha = controlledEmitter ? texel.a : unscaled ? 1.0 : texel.a * vertex.a;
        float3 emitted = texel.rgb * vertex.rgb * (strength * alpha);
        if (alpha <= 1.0 / 255.0 || (additive && RadiancePeak(emitted) <= 0.0)) continue;
        if (inspect) InterlockedOr(workList[report + 3u], channelMask);
        uint insert = min(hits.count, 3u);
        [loop]
        while (insert > 0u)
        {
            if (t >= hits.depths[insert - 1u]) break;
            hits.depths[insert] = hits.depths[insert - 1u];
            hits.layers[insert] = hits.layers[insert - 1u];
            --insert;
        }
        hits.depths[insert] = t;
        if (lighting)
        {
            // The projected solid angle already supplies distance falloff. Keep the
            // radiance of bright additive signs up to the reflection HDR ceiling.
            if (offsets.w & 0x8000u)
                emitted = LimitRadiance(emitted, 8.0) * (1.0 - smoothstep(12.0, 16.0, t));
            else
                emitted = LimitRadiance(emitted, 3.0) * (0.5 / (1.0 + 0.05 * t*t));
        }
        // Preserve occlusion and layer order when isolating native lenses.
        if (!lighting && debugView == 7u && !controlledEmitter) emitted = 0.0;
        hits.layers[insert] = float4(emitted, additive ? 1.0 : 1.0 - saturate(alpha));
        hits.count = min(hits.count + 1u, 4u);
    }
    return hits;
}

float3 PaneTransmission(RayDesc ray, float limit, uint mask);

// Direct lighting uses mesh sources alone. Guided rays need one blocker
// test for the sorted stack and no sprite or aperture state.
float4 TraceLightingEmission(RayDesc ray, float solidDistance, out float firstDistance, bool guided)
{
    uint unused;
    EmissionHits hits = GatherEmission(ray,solidDistance,unused,true,0u,false);
    firstDistance = -1.0;
    if (hits.count == 0u) return float4(0,0,0,1);
    float visibleEnd = ray.TMax;
    if (guided)
    {
        ray.TMax = hits.depths[hits.count-1u];
        float blocker;
        CountEvent(32);
        if (TraceDistance(ray,blocker)) visibleEnd = blocker + 0.03;
        if (hits.depths[0] > visibleEnd) return float4(0,0,0,1);
    }
    firstDistance = hits.depths[0];
    float4 result = float4(0,0,0,1);
    float3 transmission = 1.0;
    [loop]
    for (uint i=0u; i<hits.count && result.a > 0.0; ++i)
    {
        float t = hits.depths[i];
        if (t > visibleEnd) break;
        if (guided && t > ray.TMin)
        {
            transmission *= PaneTransmission(ray,t,8u | StorefrontMask);
            ray.TMin = asfloat(asuint(t)+1u);
        }
        result.rgb += result.a * transmission * hits.layers[i].rgb;
        result.a *= hits.layers[i].a;
    }
    return result;
}

// A deferred light illuminates surfaces but has no triangles of its own.
// Return its radiance and intersection distance. Zero distance means no hit.
float4 TraceAperture(RayDesc ray, float solidDistance, out uint dynamicEmission)
{
    dynamicEmission = 0u;
    if (lightCount == 0u || lampIndices[0].x == 0xffffffffu) return 0.0;

    const float2 start = (ray.Origin.xy - gridOrigin.xy) / 24.0;
    int2 cell = int2(floor(start));
    const int2 stepCell = int2(ray.Direction.x >= 0.0 ? 1 : -1, ray.Direction.y >= 0.0 ? 1 : -1);
    const float2 stride = 24.0 / max(abs(ray.Direction.xy), 1e-7);
    float2 boundary = (0.5 + float2(stepCell) * (0.5 - frac(start))) * stride;
    uint2 mask = 0u;
    [loop]
    for (uint k = 0; k < 32u && all(cell >= 0) && all(cell < 16); ++k)
    {
        const uint index = uint(cell.y * 16 + cell.x);
        const uint4 pair = lampMasks[index >> 1];
        mask |= (index & 1u) ? pair.zw : pair.xy;
        if (min(boundary.x, boundary.y) > solidDistance) break;
        if (boundary.x < boundary.y)
        {
            boundary.x += stride.x;
            cell.x += stepCell.x;
        }
        else
        {
            boundary.y += stride.y;
            cell.y += stepCell.y;
        }
    }

    float nearest = solidDistance;
    float3 glow = 0.0;
    [loop]
    while (any(mask != 0u))
    {
        const uint word = mask.x != 0u ? 0u : 1u;
        const uint bit = firstbitlow(mask[word]) + word * 32u;
        mask[word] &= mask[word] - 1u;
        const LocalLight lamp = lights[lampIndices[bit >> 2][bit & 3u]];
        const float facing = (lamp.flags & LightFlagSpot) ?
            smoothstep(-0.15, 0.50, -dot(ray.Direction, lamp.direction)) : 1.0;
        if (facing <= 0.0) continue;
        const float2 right = float2(lamp.direction.y, -lamp.direction.x);
        const float2 offset = right * (lamp.halfSpacing / max(length(right), 1e-4));
        const float radius = (lamp.flags & LightFlagVehicle) ? 0.13 : 0.19;
        [loop]
        for (int side = 1; side >= (lamp.halfSpacing > 0.0 ? -1 : 1); side -= 2)
        {
            const float3 delta = lamp.position + float3(offset * side, 0.0) - ray.Origin;
            const float t = dot(delta, ray.Direction);
            if (t <= ray.TMin || t - radius >= nearest) continue;
            const float3 d = delta - t * ray.Direction;
            const float d2 = dot(d,d);
            const float radius2 = radius * radius;
            if (d2 >= radius2) continue;
            const float front = t - sqrt(radius2 - d2);
            if (front < ray.TMin || front >= nearest) continue;
            nearest = front;
            dynamicEmission = (lamp.flags & LightFlagVehicle) ? 1u : FirstLampTag + bit;
            // Preserve hue under the reflection composite's per-channel HDR ceiling.
            glow = lamp.color * (facing * min(1.0, 8.0 / max(RadiancePeak(lamp.color), 1e-4)) *
                (1.0 - smoothstep(0.35, 1.0, d2 / radius2)));
        }
    }
    return nearest < solidDistance ? float4(glow,nearest) : 0.0;
}

// Keep the nearest two sprite hits exact. The remaining hits share a
// weighted layer so dense effects never require a pane query per particle.
static const float NoSprite = 1e30;

struct SpriteHit
{
    float t;
    float4 layer; // premultiplied RGB, remaining transmission
};

struct SpriteStack
{
    SpriteHit first, second;
    float tailDepth;
    float3 additive;
    float4 blended;
    float transmission;
    uint tag;
};

void KeepNearerSprite(inout SpriteHit slot, inout SpriteHit sampleHit)
{
    // Give coincident additive glows priority over alpha coverage. Break
    // colour ties consistently when the producer changes submission order.
    bool earlier = sampleHit.t < slot.t;
    if (sampleHit.t == slot.t)
    {
        float4 a = sampleHit.layer, b = slot.layer;
        earlier = a.w != b.w ? a.w > b.w : a.x != b.x ? a.x > b.x :
            a.y != b.y ? a.y > b.y : a.z > b.z;
    }
    if (earlier)
    {
        SpriteHit oldHit = slot;
        slot = sampleHit;
        sampleHit = oldHit;
    }
}

void InsertSprite(inout SpriteStack stack, float t, float3 rgb, float opacity, bool flash)
{
    if (opacity <= 0.0 && !any(rgb > 0.0)) return;
    stack.tag = flash ? SirenTag : max(stack.tag,1u);
    SpriteHit hit;
    hit.t = t;
    hit.layer = float4(rgb,1.0-opacity);
    KeepNearerSprite(stack.first,hit);
    if (hit.t == NoSprite) return;
    KeepNearerSprite(stack.second,hit);
    if (hit.t == NoSprite) return;
    stack.tailDepth = min(stack.tailDepth,hit.t);
    if (hit.layer.a == 1.0) stack.additive += hit.layer.rgb;
    else
    {
        stack.blended += float4(hit.layer.rgb,1.0-hit.layer.a);
        stack.transmission *= hit.layer.a;
    }
}

void SpriteGlow(SceneSprite s, RayDesc ray, float limit, float blocker, float3 shape, inout SpriteStack stack)
{
    float3 offset = s.position - ray.Origin;
    float centre = dot(offset,ray.Direction);
    bool flash = shape.z > 0.0;
    float t = centre - max(0.0,shape.z);
    bool planeHit = !flash && all(shape.xy > 0.001);
    if (!planeHit && (t <= ray.TMin || t >= min(limit,blocker))) return;
    float3 delta = offset - ray.Direction*centre;
    float falloff = saturate(1.0 - dot(delta,delta) / max(flash ? 1e-6 : 0.001,s.radius*s.radius));
    if (falloff <= 0.0) return;
    if (planeHit)
    {
        // A tilted billboard can straddle the blocker. Use its plane hit.
        float3 front=EyePosition()-s.position;
        if (dot(front,front)<0.001) return;
        front=normalize(front);
        float denom=dot(front,ray.Direction);
        if (abs(denom)<0.001) return;
        t=dot(front,offset)/denom;
        float3 right=normalize(cross(abs(front.z)<0.99 ? float3(0,0,1) : float3(0,1,0),front));
        float3 v=ray.Direction*t-offset;
        float2 coord=float2(dot(v,right),dot(v,cross(front,right)))/shape.xy;
        falloff=saturate(1.0-dot(coord,coord));
    }
    if (t <= ray.TMin || t >= min(limit,blocker) || falloff <= 0.0) return;
    float alpha = falloff*falloff*abs(s.opacity);
    float3 color = flash ? s.color : min(s.color,6.0);
    bool blended = s.opacity < 0.0;
    if (blended)
    {
        alpha = saturate(alpha*saturate((limit-t)/max(0.01,s.radius)));
        color = s.color;
        if (parity >= 21u)
        {
            float phase = 0.65 + 0.35 * saturate(dot(ray.Direction, sunDirection));
            float3 env = ambientColor * ambientScale + sunColor * sunIntensity * (0.45 * phase);
            color *= clamp(env, 0.15, 3.0);
        }
    }
    InsertSprite(stack,t,color*alpha,blended ? alpha : 0.0,flash);
}

// Test the finite ray segment against up to eight spatial groups. Each
// group includes the complete footprint and the pulled-forward hit position.
uint2 LocalSpriteCandidates(RayDesc ray, float limit)
{
    if (limit <= ray.TMin) return 0u;
    float norm2 = dot(ray.Direction,ray.Direction);
    if (spriteSpheres[0].w < 0.0 || !(norm2 >= 0.99 && norm2 <= 1.01))
        return 0xffffffffu;
    float invNorm2 = rcp(norm2);
    uint2 mask = 0u;
    [loop] for (uint i=0u; i<(particleCount+7u)/8u; ++i)
    {
        float4 sphere = spriteSpheres[i];
        float3 delta = sphere.xyz-ray.Origin;
        float t = clamp(dot(delta,ray.Direction)*invNorm2,ray.TMin,limit);
        float3 residual = delta-ray.Direction*t;
        // Allow for projection and cancellation along long grazing rays.
        float radius = sphere.w+0.002+1e-5*(sphere.w+t);
        if (dot(residual,residual) > radius*radius) continue;
        uint4 pair = spriteGroups[i >> 1u];
        mask |= (i & 1u) ? pair.zw : pair.xy;
    }
    return mask;
}

SpriteStack GatherSprites(RayDesc ray, float solidDistance, float blocker, bool camera)
{
    SpriteStack stack = (SpriteStack)0;
    stack.first.t = stack.second.t = stack.tailDepth = NoSprite;
    stack.transmission = 1.0;
    if ((debugView && debugView != 6u) || (!particleCount && !distantCount)) return stack;
    uint localCount = min(particleCount,64u);
    bool grouped = particleCount > 8u && particleCount <= 64u && !(disabledOptimizations & 1u);
    uint2 candidates = 0u;
    [branch] if (grouped)
    {
        candidates = LocalSpriteCandidates(ray,min(solidDistance,blocker));
        localCount = min(localCount,countbits(candidates.x)+countbits(candidates.y));
    }
    [loop] for (uint j=0u; j<localCount; ++j)
    {
        uint idx = j;
        if (grouped)
        {
            uint word = candidates.x ? 0u : 1u;
            idx = word*32u+firstbitlow(candidates[word]);
            candidates[word] &= candidates[word]-1u;
        }
        SpriteGlow(particles[idx],ray,solidDistance,blocker,particleShape[idx].xyz,stack);
    }

    // Distant proxies extend misses beyond the resident geometry.
    float2 offset = ray.Origin.xy - EyePosition().xy;
    if (distantCount && (solidDistance >= ray.TMax || solidDistance > 200.0) && dot(offset,offset) < 625.0 &&
        dot(ray.Direction.xy,ray.Direction.xy) > 0.01)
    {
        int sector = int(floor(atan2(ray.Direction.y,ray.Direction.x)*10.18591636));
        uint4 mask = farSectors[(sector+64)&63];
        if (camera) mask &= ~secondaryDistant;
        float limit = solidDistance >= ray.TMax ? 500.0 : min(500.0,solidDistance+0.5);
        [loop] for (uint k = 0; k < 4; ++k)
        {
            uint bits = mask[k];
            [loop] while (bits)
            {
                uint idx = k*32u + firstbitlow(bits);
                if (idx >= distantCount) break;
                bits &= bits-1u;
                SpriteGlow(farLights[idx],ray,limit,blocker,0.0,stack);
            }
        }
    }
    return stack;
}

float4 ReflectionEmission(RayDesc ray, float solidDistance, out float firstDistance, out uint dynamicEmission,
    uint coverOwner, uint paneMask, bool mainReflection = false, bool skipLampSpheres = false,
    bool diffuseOnly = false)
{
    dynamicEmission = 0u;
    firstDistance = -1.0;
    float4 aperture = 0.0;
    if (!skipLampSpheres && !diffuseOnly) aperture = TraceAperture(ray,solidDistance,dynamicEmission);
    bool lamp = aperture.w > 0.0;
    uint animated;
    EmissionHits hits = GatherEmission(ray,lamp ? aperture.w : solidDistance,animated,diffuseOnly,
        lamp ? 0u : coverOwner,mainReflection);
    if (animated) dynamicEmission = MergeEmissionTag(dynamicEmission,animated);
    if (debugView == 7u)
    {
        paneMask = 0u;
        aperture = 0.0;
    }

    // Only clip sprites behind opaque coverage. A transparent overlay or
    // an aperture behind a particle must never discard that particle.
    float blocker = aperture.w > 0.0 ? aperture.w : NoSprite;
    [unroll] for (uint i=0u; i<4u; ++i)
        if (i < hits.count && hits.layers[i].a == 0.0) blocker = min(blocker,hits.depths[i]);
    // Mesh radiance participates in diffuse transport. Billboard glows and
    // analytic light proxies represent a visible source only on glossy rays.
    SpriteStack sprites = (SpriteStack)0;
    sprites.first.t = NoSprite;
    if (!diffuseOnly) sprites = GatherSprites(ray,solidDistance,blocker,skipLampSpheres);
    if (sprites.tag) dynamicEmission = sprites.tag;
    if (!sprites.tag)
    {
        if (!hits.count)
        {
            if (aperture.w <= 0.0) return float4(0,0,0,1);
            firstDistance = aperture.w;
            return float4(aperture.rgb,0.0);
        }
        if (hits.layers[0].a == 0.0 || (hits.count == 1u && aperture.w <= 0.0))
        {
            firstDistance = hits.depths[0];
            return hits.layers[0];
        }
    }
    float3 scatter = sprites.blended.rgb * ((1.0-sprites.transmission)/max(0.0001,sprites.blended.a));
    float4 tail = float4(sprites.additive*sprites.transmission+scatter,sprites.transmission);

    // Merge the two sorted sequences. Filter each distinct interval once
    // and share its accumulated tint with every source behind it.
    uint meshIndex = 0u;
    float3 tint = 1.0;
    float lastT = -1.0;
    float4 result = float4(0,0,0,1);
    // Four mesh surfaces, three sprite layers and the aperture.
    [loop] for (uint stepIndex=0u; stepIndex<8u && result.a > 0.0; ++stepIndex)
    {
        float t = meshIndex < hits.count ? hits.depths[min(meshIndex,3u)] : NoSprite;
        float4 layer;
        if (sprites.first.t < t)
        {
            t = sprites.first.t;
            layer = sprites.first.layer;
            sprites.first = sprites.second;
            sprites.second.t = sprites.tailDepth;
            sprites.second.layer = tail;
            sprites.tailDepth = NoSprite;
        }
        else if (meshIndex < hits.count)
        {
            layer = hits.layers[meshIndex];
            ++meshIndex;
        }
        else
        {
            if (aperture.w <= 0.0) break;
            t = aperture.w;
            layer = float4(aperture.rgb,0.0);
        }
        if (firstDistance < 0.0) firstDistance = t;
        else if (paneMask && t > lastT) tint *= BetweenEmitters(ray,lastT,t,paneMask);
        result.rgb += result.a * tint * layer.rgb;
        result.a *= layer.a;
        lastT = t;
    }
    return result;
}

float3 TransformSurfaceNormal(float3x4 transform, float3 local)
{
    float3 a = transform[0].xyz, b = transform[1].xyz, c = transform[2].xyz;
    return float3(dot(cross(b,c),local),dot(cross(c,a),local),dot(cross(a,b),local));
}

float3 TriangleNormal(uint triangleIndex, float3x4 objectToWorld, float3 direction)
{
    const float3 objectNormal = UnpackOctUint(surfaceNormals.Load(triangleIndex * 4u));
    float3 normal = TransformSurfaceNormal(objectToWorld,objectNormal);
    const float lenSq = dot(normal, normal);
    normal = lenSq > 1e-20 && isfinite(lenSq) ? normal * rsqrt(lenSq) : -direction;
    return dot(normal, direction) > 0.0 ? -normal : normal;
}

// The same corner stream is used for opaque surfaces and thin interfaces.
// Cofactors transform normals correctly under nonuniform scales and reflection.
float3 ShadingNormal(uint offset, uint face, float2 bary, float3x4 transform,
    float3 incident, float3 geometric, float minCosine)
{
    [branch] if (offset)
    {
        uint3 codes = surfaceUvs.Load3(offset*4u + face*12u);
        float3 local = UnpackOctUint(codes.x)*(1.0-bary.x-bary.y) +
            UnpackOctUint(codes.y)*bary.x + UnpackOctUint(codes.z)*bary.y;
        float3 n = TransformSurfaceNormal(transform,local);
        float n2 = dot(n,n);
        if (n2 > 1e-20)
        {
            n *= (dot(n,incident)>0.0 ? -1.0 : 1.0)*rsqrt(n2);
            if (dot(n,geometric) > minCosine) return n;
        }
    }
    return geometric;
}

float3 VertexTint(uint c, bool packedUV)
{
    return packedUV ? float3((c>>20u)&15u,(c>>24u)&15u,c>>28u)/15.0 : UnpackRgba8(c).rgb;
}

float2 OverlayUV(uint c, bool packedUV)
{
    return packedUV ? (float2(c&1023u,(c>>10u)&1023u)-512.0)/256.0 : UnpackHalf2(c);
}

#include "dxrdecal.hlsli"

float3 ApplyDecal(RayDesc ray, float depth, float3 normal, float3 base)
{
    // A decal floating a few cm above a road spans much more ray distance at
    // grazing view angles (dh / cos(theta)). Scale the search band by 1/cos(theta)
    // so road markings ahead of the camera do not pop in only when overhead.
    float cosTheta = max(0.08, abs(dot(ray.Direction, normal)));
    float before = clamp(0.055 / cosTheta, 0.065, 0.65);
    float after = clamp(0.012 / cosTheta, 0.012, 0.12);
    ray.TMin = max(ray.TMin, depth - before);
    ray.TMax = min(ray.TMax, depth + after);
    RayQuery<RAY_FLAG_FORCE_NON_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    q.TraceRayInline(scene, RAY_FLAG_NONE, 16u, ray);
    float4 overlay = 0;
    while (q.Proceed())
    {
        if (q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE) continue;
        uint address = q.CandidateInstanceID() * MetaStride;
        uint slot = instanceMeta.Load(address + MetaDiffuseTexSlot);
        if (!slot) continue;
        uint2 streams = instanceMeta.Load2(address + MetaUvOffset);
        uint2 flags = instanceMeta.Load2(address + MetaExtraFlags);
        bool masked = (flags.x & 2u) != 0u;
        if ((masked && !streams.y) || !AcceptDecalDepth(masked,depth,q.CandidateTriangleRayT())) continue;
        float2 b = q.CandidateTriangleBarycentrics();
        float3 bary = float3(1.0-b.x-b.y,b);
        uint tri = q.CandidatePrimitiveIndex();
        float4 tint = SampleTextureRGBA(slot,SurfaceUV(streams.x,tri,bary));
        if (flags.y & 2u) tint.a = 1.0;
        if (streams.y)
        {
            uint3 rgba = surfaceUvs.Load3(streams.y*4u + tri*12u);
            if (masked)
            {
                float4 vertex = UnpackRgba8(rgba.x)*bary.x + UnpackRgba8(rgba.y)*bary.y + UnpackRgba8(rgba.z)*bary.z;
                uint weights = instanceMeta.Load(address + MetaTint);
                tint = float4(vertex.rgb,DecalMaskCoverage(weights,tint.r,tint.g,tint.b,vertex.a));
            }
            else
                tint.a *= dot(float3(rgba >> 24u)/255.0,bary);
        }
        if (tint.a < 0.02) continue;
        q.CommitNonOpaqueTriangleHit();
        overlay = tint;
    }
    return lerp(base, overlay.rgb, saturate(overlay.a));
}

float BoneCoverage(uint row, uint bone)
{
    if (bone >= 56u) return 0;
    uint word = damageTable[row*4u + (bone >> 4u)][(bone >> 2u)&3u];
    return float((word >> ((bone&3u)*8u)) & 255u) / 255.0;
}

float VertexDamage(uint row, uint data)
{
    float2 w = float2((data >> 16u)&255u,data >> 24u);
    return dot(w,float2(BoneCoverage(row,data&255u),BoneCoverage(row,(data >> 8u)&255u))) / max(1.0,w.x+w.y);
}

bool TraceShadowAny(float3 origin, float3 dir, float maxDist);

float FoamNoise(float2 p);


float PixelCone()
{
    return 2.0 / max(1.0,renderSize.y*length(worldToClip[1].xyz));
}

float MaterialLod(uint slot, float footprint)
{
    if (footprint <= 0.0) return 0.0;
    uint2 extent = texturePool.Load4((slot-1u)*16u).yz;
    return log2(max(1.0,footprint*sqrt(float(extent.x)*float(extent.y))));
}

// A conical footprint projects to an ellipse at grazing angles. Its area
// matches MaterialLod, with the longer axis projected into the UV basis.
float4 SampleFinishMap(uint slot, float2 uv, float lod, float4 gradients)
{
    if (any(gradients != 0.0))
    {
        uint flagsTex = texturePool.Load((slot-1u)*16u+12u);
        if (flagsTex & 65536u)
        {
            uint idx = (flagsTex >> 17u) & 8191u;
            float4 value = bindlessTextures[NonUniformResourceIndex(idx)].SampleGrad(
                anisoSampler,uv,gradients.xy,gradients.zw);
            if (flagsTex & 1u) value.rgb = DecodeSrgb(value.rgb);
            return value;
        }
    }
    return SampleTextureRGBALod(slot,uv,lod);
}

// Resolve flakes in object space so the grain travels with a moving part.
// Fade toward the mean before a pixel footprint spans a whole cell.
float FinishGrain(float3 local, float footprint)
{
    // Rotate away from the principal modelling planes so a flat panel
    // cannot lie entirely on a cell boundary.
    float3 cell = (local-((local.x+local.y+local.z)*(2.0/3.0)))*230.0;
    uint3 id = asuint(int3(floor(cell)));
    uint h = Hash(id.x ^ Hash(id.y ^ Hash(id.z)));
    float3 center = 0.24+0.52*float3(h&255u,(h>>8u)&255u,(h>>16u)&255u)/255.0;
    float3 d = frac(cell)-center;
    float r = length(d);
    float filterWidth = clamp(footprint*115.0,0.045,0.26);
    float3 edge = min(frac(cell),1.0-frac(cell));
    float fleck = (1.0-smoothstep(0.25-filterWidth,0.25+filterWidth,r)) *
        smoothstep(0.0,filterWidth,min(edge.x,min(edge.y,edge.z)));
    return (fleck*(0.6+0.8*float(h>>24u)/255.0)-0.07)*(1.0-smoothstep(0.25,1.0,footprint*230.0));
}

float3 PoseDelta(uint word)
{
    uint2 code = surfaceUvs.Load2(word*4u);
    return float3(UnpackHalf2(code.x),f16tof32(code.y));
}

float3 PreviousPose(float3 position, uint tableOffset, uint primitiveId, float2 bary)
{
    if (!tableOffset || (tableOffset & 0x80000000u)) return position;
    uint3 words = tableOffset - surfaceUvs.Load3(tableOffset*4u+primitiveId*12u);
    return position + PoseDelta(words.x)*(1.0-bary.x-bary.y) +
        PoseDelta(words.y)*bary.x + PoseDelta(words.z)*bary.y;
}

bool ResolveMaterial(RayDesc ray, bool coarse, inout HitInfo info, uint instanceId,
    uint primitiveId, float2 bary, float3x4 objectToWorld, float3 objectPosition, float coneWidth = 0.0)
{
    const uint4 meta = instanceMeta.Load4(instanceId * MetaStride);
    const uint address = instanceId * MetaStride;
    const uint4 stamp = instanceMeta.Load4(address + MetaMotionFrame);
    const uint4 surface = instanceMeta.Load4(address + MetaSurface);
    uint2 temporal = instanceMeta.Load2(address+MetaHistoryOwner);
    info.detailCode = (temporal.y & 0x80000000u) ? temporal.y & 15u : 0u;
    info.historyOwner = temporal.x;
    info.dynamic = info.dynamic || temporal.x != 0u;
    info.dry = (surface.x & 1u) != 0u;
    const uint profile = (surface.x & 16384u) ? ((meta.w >> 24u) & 7u) : 0u;
    float4 detail = 0.0;
    float dirtMask = -1.0;
    const uint triIndex = meta.x + primitiveId;
    info.worldNormal = TriangleNormal(triIndex, objectToWorld, ray.Direction);
    float3 geometricNormal = info.worldNormal;
    uint2 faceOct = uint2(round(saturate(PackOctNormal(geometricNormal)*0.5+0.5)*65535.0));
    info.faceOct = max(1u,faceOct.x | (faceOct.y<<16u));

    const uint diffuseSlot = meta.z;
    const uint albedoRgb = meta.y & 0x00ffffffu;
    const bool pbrMaps = (surface.x & 0xc000u) == 0xc000u;
    // Protocol 39 PBR imports use the color stream. Live rigid meshes
    // carry an independent normal stream alongside artist colors or UV1.
    const uint normalOffset = stamp.y >> 1u;
    uint baseNormal = normalOffset;
    if (!baseNormal && pbrMaps) baseNormal = instanceMeta.Load(address + MetaColorOffset);
    const uint family = stamp.w & 0x00ffffffu;
    const bool plainWorld = ((meta.y >> 24u) & 255u) <= 3u && !(stamp.y & 1u) &&
        !(family & ~(524288u | 8388608u)) && (surface.x & 2u) &&
        !(surface.x & (16u | 128u | 256u | 1024u | 16384u));
    const bool simpleOpaque = !(qualityFlags & 16777216u) && coarse && plainWorld &&
        (surfaceWetness.x <= 0.0 || (surface.x & 1u));
#ifdef DXR_CONTINUATION
    // A broad secondary footprint on distant rough, static geometry uses
    // the geometric normal. Keep interpolated normals on polished surfaces.
    if (simpleOpaque && family && !info.dynamic && diffuseSlot && coneWidth >= 0.5 && info.t >= 12.0)
        baseNormal = 0u;
#endif
    info.worldNormal = ShadingNormal(baseNormal,primitiveId,bary,objectToWorld,ray.Direction,
        geometricNormal,normalOffset ? 0.0 : -1.0);
    float normalVariance = 0.0;
    float polished = 0.0;
    float2 roughMetal = 1.0;
    const bool flakeFinish = (surface.x & (65536u|1024u)) == 65536u && !pbrMaps;
    const uint normalLayout = ((surface.x & 1024u) || pbrMaps) ? 0u : (surface.x >> 20u) & 7u;
    const bool glossInAlpha = flakeFinish || (surface.x & (524288u|1024u)) == 524288u;
    float grain = 0.0;
    const bool isVehicle = ((meta.y >> 24) & 4u) != 0u;
    info.vehicleOwner = isVehicle ? surface.w : 0u;
    info.specular = 0.04;
    info.roughness = 0.45;
    info.coatStrength = 1.0;
    if (diffuseSlot != 0u)
    {
        const uint4 material = instanceMeta.Load4(instanceId * MetaStride + MetaUvOffset);
        float2 uv = SurfaceUV(material.x,primitiveId,float3(1.0-bary.x-bary.y,bary));
        float footprint = 0.0;
        if (giMode & RasterIndependent)
        {
            float density = asfloat(surfaceUvs.Load((UVWords(material.x)-1u-primitiveId)*4u));
            // Area stretch for mirrored and non-uniform transforms.
            float3x3 linearPart = (float3x3)objectToWorld;
            float areaScale = abs(determinant(linearPart))/max(1e-6,length(mul(geometricNormal,linearPart)));
            float worldScale = sqrt(max(1e-6,areaScale));
            float incidence = max(0.15,abs(dot(geometricNormal,ray.Direction)));
            footprint = max(coneWidth,info.t*PixelCone())*density/(worldScale*sqrt(incidence));
        }
        float4 gradients = 0.0;
        bool detailSurface = profile >= 1u && profile <= 4u;
        [branch] if (!coarse && (giMode & RasterIndependent) && ((flakeFinish && info.t < 14.0) ||
            (detailSurface && info.t < 28.0) || (isVehicle && (stamp.w & 2u) && info.t < 16.0)))
        {
            float incidence = max(0.15,abs(dot(geometricNormal,ray.Direction)));
            float pixelSize = max(coneWidth,info.t*PixelCone())*rsqrt(incidence);
            if (flakeFinish) grain = FinishGrain(objectPosition,pixelSize);
            if (material.z && footprint > 0.0)
            {
                uint2 axes = surfaceUvs.Load2(material.z*4u+primitiveId*8u);
                float3 t = mul((float3x3)objectToWorld,UnpackOctUint(axes.x));
                float3 b = mul((float3x3)objectToWorld,UnpackOctUint(axes.y));
                float2 major = float2(dot(ray.Direction,t),dot(ray.Direction,b));
                float len2 = dot(major,major);
                major = len2 > 1e-8 ? major*rsqrt(len2) : float2(1,0);
                gradients = float4(major*rsqrt(incidence),float2(-major.y,major.x)*sqrt(incidence))*footprint;
            }
        }
        const bool emissive = ((meta.y >> 24) & 32u) != 0u;
        const uint normalSlot = emissive ? 0u : material.w & 65535u;
        const uint specSlot = emissive ? 0u : material.w >> 16;
        if (emissive)
        {
            bool animated;
            float unused = 0.0;
            float uvArea;
            uv = EmissionUV(material.w, uv, unused, animated, uvArea);
            footprint *= sqrt(uvArea);
            info.emissionChanged = animated || (nightChanged != 0u && ((meta.y >> 24) & 128u) != 0u);
            info.dynamic = info.dynamic || info.emissionChanged;
        }
        float coarseLod = footprint > 0.0 ? max(1.0,MaterialLod(diffuseSlot,footprint)) :
            clamp(log2(max(info.t,1.0)*0.25),2.0,6.0);
        // Dry opaque world hits with no auxiliary maps only need albedo.
        // Match the common family clamps and retain all cache identifiers.
        [branch] if (simpleOpaque)
        {
            float3 base = SampleTextureRGBALod(diffuseSlot, uv, coarseLod).rgb;
            if (surface.x & 64u) base *= UnpackRgba8(surface.z).rgb;
            info.albedo = clamp(base, 0.02, 0.92);
            info.staticBuilding = (stamp.z & 1u) != 0u;
            info.textured = true;
            info.diffuseSlot = diffuseSlot;
            info.meshKey = meta.x;
            info.triangleKey = triIndex;
            info.family = family;
            info.roughness = (family & 524288u) ? 0.67 : (family & 8388608u) ? 0.58 : 0.45;
            info.slot = meta.w;
            return true;
        }
        if (!coarse && normalSlot && material.z)
        {
            const uint2 axes = surfaceUvs.Load2(material.z * 4u + primitiveId * 8u);
            const float3x3 rotation = (float3x3)objectToWorld;
            const float3 tangent = mul(rotation, UnpackOctUint(axes.x));
            const float3 bitangent = mul(rotation, UnpackOctUint(axes.y));
            float normalLod = MaterialLod(normalSlot,footprint);
            float4 bump = SampleFinishMap(normalSlot,uv,normalLod,gradients);
            uint scaleCode = ((surface.x & 1024u) || pbrMaps) ? 0u : surface.x >> 25u;
            float normalScale = scaleCode ? float(scaleCode-1u)/32.0 : (pbrMaps ? 1.0 : 0.65);
            float2 xy = ReadNormalChannels(bump,normalLayout);
            if (normalLod > 0.0)
            {
                // Approximate slope variance lost to minification from two adjacent footprints.
                float4 detailBump = SampleTextureRGBALod(normalSlot,uv,max(0.0,normalLod-1.0));
                float2 fine = ReadNormalChannels(detailBump,normalLayout);
                float2 delta = (xy-fine) * (scaleCode ? normalScale : 1.0);
                normalVariance = min(0.12,0.5*dot(delta,delta));
            }
            const float3 n = info.worldNormal;
            if (abs(dot(cross(tangent, bitangent), n)) > 0.01)
            {
                const float3 t = normalize(tangent - n * dot(tangent, n));
                const float3 b = cross(n, t) * sign(dot(cross(n, t), bitangent));
                const float nz = sqrt(saturate(1.0 - dot(xy, xy)));
                info.worldNormal = normalize(n * max(pbrMaps ? 0.0 : 0.35, nz) +
                    (t * xy.x + b * xy.y) * normalScale);
            }
        }
        float specVariation = 0.0;
        if (pbrMaps && specSlot)
            roughMetal = SampleTextureRGBALod(specSlot,uv,MaterialLod(specSlot,footprint)).gb;
        else if (!coarse && specSlot)
        {
            const float4 mapValue = SampleFinishMap(specSlot,uv,MaterialLod(specSlot,footprint),gradients);
            const float3 spec = mapValue.rgb;
            const uint channel = (meta.w >> 27u) & 3u;
            if (profile && channel)
            {
                const float intensity = channel == 1u ? spec.r : channel == 2u ? spec.g : spec.b;
                specVariation = (0.5 - intensity) * 0.5;
            }
            uint component = (surface.x>>17u)&3u;
            float reflectance = glossInAlpha ? (component==3u ? spec.b : component==2u ? spec.g : spec.r) : spec.r;
            // The instance tag retains the authored channel weights even
            // when transition coverage occupies the surface flags.
            bool maskedFinish = (stamp.w & 16u) != 0u;
            uint weightExponent = (stamp.w >> 5u) & 3u;
            if (maskedFinish || weightExponent != 0u || (surface.x & (16777216u | 1024u | 64u)) == 16777216u)
            {
                float4 weights = UnpackRgba8(surface.z);
                reflectance = saturate(dot(spec,weights.rgb)*float(1u << weightExponent));
                float power = weights.a * weights.a * 2048.0 * saturate(mapValue.a);
                info.roughness = sqrt(rsqrt(1.0 + 0.5 * power));
            }
            else
                info.roughness = flakeFinish ? pow(2.0/(2.0+190.0*mapValue.a),0.25) :
                    lerp(0.75, 0.18, glossInAlpha ? mapValue.a : spec.g);
            info.specular = lerp(0.015, 0.15, reflectance);
            if (maskedFinish)
            {
                float4 finish = UnpackRgba8(meta.w);
                polished = smoothstep(finish.x,finish.y,reflectance)*saturate(mapValue.a);
                info.specular = lerp(info.specular,reflectance*finish.z,polished);
                info.roughness *= lerp(1.0,finish.w,polished);
            }
        }
        if (profile >= 1u && profile <= 4u && !coarse && info.t < 28.0)
        {
            float2 detailUV = uv;
#ifdef DXR_RASTER
            // The profile atlas stores relief contrast, not measured height.
            // Offset only the tiled detail layer so cutouts and decals stay registered.
            float3 detailT = 0.0, detailB = 0.0;
            if (material.z && !isVehicle)
            {
                uint2 axes = surfaceUvs.Load2(material.z * 4u + primitiveId * 8u);
                float3 t = mul((float3x3)objectToWorld,UnpackOctUint(axes.x));
                float3 b = mul((float3x3)objectToWorld,UnpackOctUint(axes.y));
                float3 n = info.worldNormal;
                float handedness = dot(cross(t,b),n);
                if (abs(handedness) > 0.01)
                {
                    detailT = normalize(t-n*dot(n,t));
                    detailB = cross(n,detailT)*sign(handedness);
                    if (info.t < 10.0)
                    {
                        float2 slope = float2(dot(ray.Direction,detailT),dot(ray.Direction,detailB));
                        float cosine = abs(dot(n,ray.Direction));
                        float fade = smoothstep(0.1,0.35,cosine)*(1.0-smoothstep(4.0,10.0,info.t));
                        // Only the final displaced sample needs anisotropic filtering.
                        uint level = min(4u,uint(log2(max(1.0,footprint*1024.0))));
                        float height = DetailLevel(profile,uv,level).w;
                        detailUV -= slope*(0.003*height*fade/max(cosine,0.35));
                    }
                }
            }
#endif
            detail = SurfaceDetail(profile,detailUV,info.t,gradients);
            detail.z += specVariation;
            detail *= saturate((28.0-info.t)/16.0);
            float3 relief = float3(detail.xy,detail.x-detail.y);
#ifdef DXR_RASTER
            if (any(detailT != 0.0)) relief = detailT*detail.x + detailB*detail.y;
#endif
            // The denoised camera resolves direct light on the base normal.
            // Retain small-scale relief and cavity contrast at close range.
            float nearDetail = (giMode & RasterIndependent) ? (1.0-smoothstep(3.0,14.0,info.t)) : 0.0;
            info.worldNormal = normalize(info.worldNormal + (0.24 + 0.16*nearDetail)*relief);
        }
        float lod = coarse ? coarseLod : (footprint > 0.0 ? MaterialLod(diffuseSlot,footprint) :
            (info.t > 45.0 ? clamp(log2(info.t*0.022),0.0,1.5) : 0.0));
        float3 tex = SampleFinishMap(diffuseSlot,uv,lod,gradients).rgb;
#ifdef DXR_RASTER
        // Soft distance pre-filtering on far primary surfaces reduces texture
        // aliasing/moire without hardware mipmaps in the RGBA8 texture pool.
        if (!coarse && info.t > 28.0 && (texturePool.Load4((diffuseSlot - 1u) * 16u).w & (1u << 16u)) == 0u)
        {
            float spread = min(0.012, (info.t - 28.0) * 0.00012);
            tex = 0.5 * tex +
                  0.25 * SampleTexturePool(diffuseSlot, uv + float2(spread, spread * 0.6)) +
                  0.25 * SampleTexturePool(diffuseSlot, uv - float2(spread * 0.6, spread));
        }
#endif
        if ((surface.x & (8388608u | 1024u)) == 8388608u && albedoRgb != 0u)
        {
            // Preserve coloured decals and dark detail on a neutral base.
            const float3 paint = float3(albedoRgb & 255u, (albedoRgb >> 8) & 255u, (albedoRgb >> 16) & 255u) * (1.0 / 255.0);
            const float texMin = min(tex.r, min(tex.g, tex.b));
            const float texMax = max(tex.r, max(tex.g, tex.b));
            const float neutral = saturate(1.0 - (texMax - texMin) * 4.0) * smoothstep(0.45, 0.85, texMin);
            tex = lerp(tex, tex * paint, neutral);
        }
        else if (surface.x & 64u)
            tex *= UnpackRgba8(surface.z).rgb;
        float2 uv1 = uv;
        bool vertexTint = (stamp.w & 2u) != 0u;
        bool secondUV = (surface.x & 4u) != 0u;
        if (material.y && (vertexTint || (isVehicle && surface.y && secondUV)))
        {
            const uint3 aux = surfaceUvs.Load3(material.y * 4u + primitiveId * 12u);
            const float a = 1.0-bary.x-bary.y;
            if (vertexTint)
                tex *= VertexTint(aux.x,secondUV)*a + VertexTint(aux.y,secondUV)*bary.x + VertexTint(aux.z,secondUV)*bary.y;
            if (secondUV)
                uv1 = OverlayUV(aux.x,vertexTint)*a + OverlayUV(aux.y,vertexTint)*bary.x + OverlayUV(aux.z,vertexTint)*bary.y;
        }
        if (isVehicle && surface.y)
        {
            if (surface.y >> 16u)
            {
                float4 livery = SampleTextureRGBA(surface.y >> 16u, uv1);
                tex = lerp(tex,livery.rgb,livery.a);
            }
            if (surface.y & 65535u)
                dirtMask = SampleTexturePool(surface.y & 65535u, (surface.x & 8u) ? uv : uv1).r;
        }
        if (!isVehicle && (surface.x & 8u) && surface.y && material.y)
        {
            const uint3 cdata = surfaceUvs.Load3(material.y * 4u + primitiveId * 12u);
            const float4 vc = UnpackRgba8(cdata.x) * (1.0 - bary.x - bary.y) +
                UnpackRgba8(cdata.y) * bary.x + UnpackRgba8(cdata.z) * bary.y;
            if (surface.y >> 16u)
                tex = lerp(tex, SampleTextureRGBALod(surface.y >> 16u, uv, lod).rgb, saturate(vc.r));
            if (surface.y & 65535u)
                tex = lerp(tex, SampleTextureRGBALod(surface.y & 65535u, uv, lod).rgb, saturate(vc.g));
        }
        if (!isVehicle && surface.w && material.y && (surface.x & 128u))
        {
            uint row = (surface.w >> 16u) - 1u;
            uint3 data = surfaceUvs.Load3(material.y * 4u + primitiveId * 12u);
            float coverage = dot(float3(1.0-bary.x-bary.y,bary),
                float3(VertexDamage(row,data.x),VertexDamage(row,data.y),VertexDamage(row,data.z)));
            if (coverage > 0.001)
            {
                float4 layer = SampleTextureRGBA(surface.w & 65535u,uv);
                tex = lerp(tex,layer.rgb,layer.a*coverage);
            }
        }
        // Opt-in inverse illumination for diffuse maps with painted shadows.
        // Estimate the low-frequency light field without changing chromaticity.
        if (surface.x & 256u)
        {
            float3 base = 0;
            [unroll] for (int k = 0; k < 4; ++k)
            {
                float2 offset = float2((k&1) ? 0.055 : -0.055, (k&2) ? 0.055 : -0.055);
                base += SampleTextureRGBA(diffuseSlot,uv + offset).rgb * 0.25;
            }
            tex *= clamp(0.35 / max(0.04,dot(base,float3(0.2126,0.7152,0.0722))),0.5,2.0);
        }
        info.albedo = clamp(tex, 0.02, 0.92);
    }
    else if (albedoRgb != 0u)
    {
        const float3 rgb = float3(albedoRgb & 255u, (albedoRgb >> 8) & 255u, (albedoRgb >> 16) & 255u) * (1.0 / 255.0);
        info.albedo = clamp(rgb, 0.06, 0.90);
    }
    else
    {
        info.albedo = float3(0.45, 0.45, 0.46);
    }
    info.staticBuilding = (stamp.z & 1u) != 0u;
    info.ticker = (stamp.w & 256u) != 0u; // Animated emissive backing
    // Restrict material overrides to known shader families. Keep the texture
    // response within each family, including the coarse fallback without maps.
    info.textured = diffuseSlot != 0u;
    info.diffuseSlot = diffuseSlot;
    // The triangle offset identifies the resident BLAS even on emissive
    // materials, where meta.w holds a multiplier instead of the mesh hash.
    info.meshKey = meta.x;
    info.triangleKey = triIndex;
    info.family = (stamp.w & 0x00ffff8eu) | ((surface.x & 16u) ? 1u : 0u);
    info.foliage = (stamp.w & (1024u | 65536u)) != 0u;
    if (info.foliage)
    {
        info.specular = min(info.specular, 0.035);
        info.roughness = max(info.roughness, 0.62);
    }
    else if (stamp.w & 16384u)
    {
        // Thin cards expose subpixel changes in the normal and specular maps.
        info.specular = min(info.specular,0.045);
        info.roughness = max(info.roughness,0.48);
    }
    else if (stamp.w & 2048u)
    {
        if (!(surface.x & 16384u))
        {
            info.specular = clamp(info.specular, 0.06, 0.14);
            info.roughness = clamp(info.roughness * 0.45, 0.04, 0.24);
        }
    }
    else if (stamp.w & 512u)
    {
        info.specular = 0.04;
        info.roughness = min(info.roughness, 0.16);
    }
    else if ((meta.y >> 24) & 8u)
    {
        info.specular = min(info.specular, 0.055);
        info.roughness = max(info.roughness, 0.38);
    }
    float mud = 0.0;
    if (isVehicle && !(surface.x & 32u) && !(stamp.w & 8192u) && (stamp.w >> 24u))
    {
        if (dirtMask < 0.0) dirtMask = 1.0 - smoothstep(-0.45,0.85,objectPosition.z);
        mud = (float(stamp.w >> 24u)/255.0) * dirtMask;
    }
    // Optional texture-driven coating. Apply the finish to the pigment
    // before wetness, deposited dirt and decals change the surface.
    if (stamp.w & 1u)
    {
        float clean = 1.0-mud;
        info.coatStrength = float((meta.w & 63u)-1u)*(clean/31.0);
        float ceiling = max(0.04,float((meta.w>>6u)&31u)/31.0);
        info.roughness = lerp(info.roughness,min(info.roughness,ceiling),saturate(info.coatStrength));
        float richness = float((meta.w>>11u)&63u)/31.0;
        float3 tint = float3(uint3(meta.w>>17u,meta.w>>22u,meta.w>>27u)&31u)*0.005;
        float edge = 1.0-saturate(-dot(ray.Direction,info.worldNormal));
        float luma = dot(info.albedo,float3(0.2126,0.7152,0.0722));
        info.albedo = saturate(info.albedo + clean*((info.albedo-luma)*(richness-1.0)+tint*edge*edge));
    }
    if (stamp.w & 262144u)
    {
        info.specular = max(info.specular, 0.24);
        info.roughness = clamp(info.roughness, 0.19, 0.56);
    }
    // Keep the porous substrate rough outside the polished mask.
    if (stamp.w & (524288u | 1048576u)) info.roughness = max(info.roughness, 0.67*(1.0-polished));
    if (stamp.w & 2097152u) info.specular = clamp(info.specular,0.035,0.06);
    if (stamp.w & 8388608u)
    {
        info.roughness = max(info.roughness,0.58);
        info.specular = min(info.specular,0.06);
    }
    float wetLimit = 0.14;
    info.customPbr = (surface.x & 16384u) != 0u;
    if (info.customPbr)
    {
        if (!profile && (info.family & 2048u)) info.coatCode = meta.w>>27u;
        const uint3 codes = uint3(meta.w, meta.w >> 8u, meta.w >> 16u) & 255u;
        const float3 values = (float3(codes) - 1.0) / 254.0;
        if (codes.x) info.roughness = (codes.x == 1u && codes.y >= 250u) ? 0.01 : max(0.045, values.x * roughMetal.x);
        if (profile >= 1u && profile <= 4u) wetLimit = values.y;
        else if (codes.y) info.metallic = values.y * roughMetal.y;
        if (codes.z) info.specular = values.z;
    }
    if (profile >= 1u && profile <= 4u)
    {
        // Both paths share the texture detail, so screen hits and the irradiance cache remain usable.
        info.customPbr = false;
        float cavities = (giMode & RasterIndependent) ? saturate(-detail.w)*(1.0-smoothstep(3.0,14.0,info.t)) : 0.0;
        info.albedo *= (1.0+detail.w*0.22)*(1.0-0.32*cavities);
        info.roughness = saturate(info.roughness + detail.z * 0.16);
        if (meta.w & 0x80000000u)
            info.albedo = profile == 1u ? float3(0.08,0.35,1) : profile == 2u ? float3(0.1,0.9,0.8) :
                profile == 3u ? float3(0.9,0.55,0.1) : float3(0.9,0.12,0.2);
    }
    const bool cloth = ((meta.y >> 24) & 8u) || (stamp.w & 1048576u);
    float damp = isVehicle ? surfaceWetness.y : cloth ? surfaceWetness.z : surfaceWetness.x;
    damp *= smoothstep(isVehicle || cloth ? -0.5 : 0.35, 0.95, info.worldNormal.z);
    if ((stamp.w & (512u | 16384u)) || info.dry) damp = 0.0;
    if (surface.x & 16u) damp *= 0.5;
#ifndef DXR_COMPACT_TRACE
    // Limit extra roof queries to wet, nearby hits.
    if (damp > 0.01 && info.t < (coarse ? 8.0 : 28.0))
    {
        float3 origin = ray.Origin + ray.Direction * info.t + info.worldNormal * 0.04;
        // The camera also needs the taller bridge test. Remember a clear
        // result so that exposed roads do not pay for both traversals.
        info.checkedShelter = (giMode & RasterIndependent) && !coarse && !info.dynamic && info.worldNormal.z > 0.65;
        if (TraceShadowAny(origin,float3(0,0,1),info.checkedShelter ? 45.0 : 24.0))
        {
            info.dry = true;
            damp = 0.0;
        }
        else if (!(qualityFlags & 32u) && !cloth && !coarse)
        {
            // Keep paint variations attached to the car. Recesses in the
            // road retain a thicker film as the exposed areas dry.
            float2 uv = isVehicle ? objectPosition.xy*3.0 : origin.xy;
            float depth = 0.68*FoamNoise(uv*0.52) + 0.32*FoamNoise(uv*2.35);
            float drying = saturate(damp - surfaceWetness.w);
            float film = saturate(damp + (depth-0.5) * (0.32+0.9*drying) * saturate(4.0*damp));
            float fade = 1.0-smoothstep(14.0,28.0,info.t);
            damp = lerp(damp,film,fade);
            wetLimit *= lerp(1.0,1.22-0.58*film,fade);
        }
    }
#endif
    if (!(qualityFlags & 131072u) && damp > 0.001 && !info.customPbr && !profile)
    {
        // Absorbing materials darken before they develop a glossy film.
        // On exposed paint or metal the water stays on the surface.
        bool porous = cloth || (stamp.w & 524288u);
        bool coated = (stamp.w & (2048u | 262144u | 2097152u)) != 0u;
        if (porous)
        {
            info.albedo *= 1.0 - 0.12*damp;
            wetLimit = max(wetLimit,0.29);
            damp *= 0.76 + 0.24*damp;
        }
        else if (coated || (stamp.w & 8388608u))
        {
            float film = damp * saturate(0.45+surfaceWetness.w);
            wetLimit = min(wetLimit,coated ? 0.095 : 0.13);
            info.specular = lerp(info.specular,max(info.specular,coated ? 0.075 : 0.055),film);
        }
    }
    info.roughness = lerp(info.roughness, min(info.roughness, cloth ? 0.38 : wetLimit), damp);
#ifdef DXR_RASTER
    if (!coarse && info.t < 110.0)
#else
    if (!coarse && info.t < 35.0 && budgetPressure < 0.75)
#endif
        info.albedo = ApplyDecal(ray, info.t, info.worldNormal, info.albedo);
    info.albedo *= 1.0 - damp * (cloth ? 0.28 : isVehicle ? 0.04 : 0.16);
    if (mud > 0.0)
    {
        info.albedo = lerp(info.albedo, float3(0.13,0.102,0.074), 0.48*mud);
        info.roughness = lerp(info.roughness, 0.34-0.14*damp, mud);
    }
    if (flakeFinish && !coarse && (giMode & RasterIndependent))
    {
        // Keep the clear coat smooth. The grains vary the base pigment and
        // reflected energy, without perturbing the mirror direction.
        grain *= 1.0-saturate(damp);
        info.albedo = saturate(info.albedo*(1.0+0.22*grain)+0.018*grain);
        info.specular = saturate(info.specular*(1.0+0.7*grain));
        info.flakes = 1u+uint(round(saturate(grain)*2.0));
    }
    info.roughness = sqrt(saturate(info.roughness*info.roughness+normalVariance));
    if ((stamp.y & 1u) && stamp.x == frame)
    {
        objectPosition = PreviousPose(objectPosition,temporal.y,primitiveId,bary);
        const float3 world = ray.Origin + ray.Direction * info.t;
        const float4 localPos = float4(objectPosition, 1.0);
        const float3 previous = float3(dot(asfloat(instanceMeta.Load4(address + MetaPrevious)), localPos),
            dot(asfloat(instanceMeta.Load4(address + MetaPrevious+16u)), localPos), dot(asfloat(instanceMeta.Load4(address + MetaPrevious+32u)), localPos));
        const float3 delta = previous - world;
        if (dot(delta, delta) < 64.0) info.motion = float4(delta, 1.0);
    }
    info.slot = ((surface.x & 16384u) || (stamp.w & 17u)) ? Hash(meta.x ^ meta.w) : meta.w;
    info.dynamic = info.dynamic || info.ticker || ((meta.y >> 24) & (4u | 8u)) != 0u || dot(info.motion.xyz, info.motion.xyz) > 1e-6;
    return true;
}

// Metres, IOR and absorption relative to a reference sheet. Old scene
// packets have no tagged override, so keep their original response.
// Thickness, IOR, relative optical path and optional diffuse surface coverage mode.
float4 PaneOptics(uint address, bool rigid)
{
    float reference = rigid ? 0.005 : 0.012;
    uint code = instanceMeta.Load(address+MetaMeshSlot);
    if ((code>>29u) == 5u && (instanceMeta.Load(address+MetaExtraFlags) & 131072u) &&
        !(instanceMeta.Load(address+MetaSurface) & 16384u) && !(instanceMeta.Load(address+MetaAlbedoAndFlags) & 0x60000000u))
    {
        float thickness = float(code & 65535u)*1e-6;
        float ior = float((code>>16u)&4095u)*0.001;
        if (thickness > 0.0 && ior >= 1.0 && ior <= 4.0)
            return float4(thickness,ior,thickness/reference,float((code>>28u)&1u));
    }
    return float4(reference,1.5,1.0,0.0);
}

float3 GlassExitOffset(float3 dir, float3 normal, float2 optics)
{
    float3 inside = refract(dir,normal,rcp(optics.y));
    return (inside-dir*dot(inside,dir)) * (optics.x/max(0.1,-dot(normal,inside)));
}

struct SurfaceHit
{
    uint instanceId, primitiveId;
    float2 bary;
    float3 local;
    float t;
    float3 shift;
    bool front, moving;
};

// Some thin surfaces have two coincident triangles with different materials
// and opposite winding. Hardware is free to return either one at equal depth.
// Only revisit the depth of a static back face. A lone back face stays visible.
void PreferFacingSide(RayDesc ray, float3x4 transform, inout SurfaceHit hit)
{
    uint address = hit.instanceId*MetaStride;
    if (!(instanceMeta.Load(address+MetaBlockerInfo) & 1u)) return;
    uint tri = instanceMeta.Load(address)+hit.primitiveId;
    float3 localNormal = UnpackOctUint(surfaceNormals.Load(tri*4u));
    if (dot(TransformSurfaceNormal(transform,localNormal),ray.Direction) <= 0.0) return;

    float tolerance = max(0.0001,hit.t*3e-6);
    ray.TMin = max(ray.TMin,hit.t-tolerance);
    ray.TMax = min(ray.TMax,hit.t+tolerance);
    float3 weights = float3(1.0-hit.bary.x-hit.bary.y,hit.bary);
    RayQuery<RAY_FLAG_FORCE_NON_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> pair;
    pair.TraceRayInline(scene,RAY_FLAG_NONE,CameraMask,ray);
    while (pair.Proceed())
    {
        if (pair.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE) continue;
        uint other = pair.CandidateInstanceID()*MetaStride;
        if (!(instanceMeta.Load(other+MetaBlockerInfo) & 1u)) continue;
        uint face = instanceMeta.Load(other)+pair.CandidatePrimitiveIndex();
        if (face == tri || dot(localNormal,UnpackOctUint(surfaceNormals.Load(face*4u))) > -0.99999) continue;
        float3x4 m = pair.CandidateObjectToWorld3x4();
        if (any(m[0] != transform[0]) || any(m[1] != transform[1]) || any(m[2] != transform[2])) continue;
        // The same corners in reverse cyclic order must interpolate the same point.
        float2 b = pair.CandidateTriangleBarycentrics();
        if (!all(abs(b-weights.zy)<0.002) && !all(abs(b-weights.xz)<0.002) && !all(abs(b-weights.yx)<0.002)) continue;
        if (!KeepLod(instanceMeta.Load(other+MetaSurface),ray.Direction)) continue;
        hit.instanceId = pair.CandidateInstanceID();
        hit.primitiveId = pair.CandidatePrimitiveIndex();
        hit.bary = b;
        hit.front = pair.CandidateTriangleFrontFace();
        return;
    }
}

bool IntersectMaterial(RayDesc ray, uint rayFlags, bool coarse, bool bend,
    out SurfaceHit surfaceHit, out float3x4 transform, uint solidMask = WorldMask)
{
    surfaceHit = (SurfaceHit)0;
    transform = (float3x4)0;
    RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> query;
#ifdef DXR_COMPACT_TRACE
    bend = false;
#endif
    float nearestPane = min(24.0,ray.TMax);
    bool panes = bend && !coarse && !debugView && budgetPressure < 0.5 && nearestPane > ray.TMin;
    [branch] if (panes)
    {
        RayDesc segment = ray;
        segment.TMax = nearestPane;
        panes = !EmptySegment(segment,0u);
    }
    float secondPane = nearestPane;
    float3 shift = 0.0, secondShift = 0.0;
    bool layered = !(qualityFlags & 32768u) && budgetPressure < 0.35;
    bool secondMoving = false;
    bool movingPane = false;
    query.TraceRayInline(scene, rayFlags, solidMask | (panes ? 8u : 0u), ray);
    while (query.Proceed())
    {
        if (query.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE) continue;
        const uint address = query.CandidateInstanceID()*MetaStride;
        if (panes && (instanceMeta.Load(address + MetaExtraFlags) & 131072u))
        {
            float paneT = query.CandidateTriangleRayT();
            if (paneT >= (layered ? secondPane : nearestPane)) continue;
            bool rigid = (instanceMeta.Load(address+MetaAlbedoAndFlags) & 0x04000000u) != 0u;
            float2 optics = PaneOptics(address,rigid).xy;
            // A diffuse sheet cannot bend the ray or consume a refraction slot.
            if (optics.y == 1.0) continue;
            uint slot = instanceMeta.Load(address+MetaDiffuseTexSlot);
            float coverage = 1.0;
            if (slot)
            {
                float2 b = query.CandidateTriangleBarycentrics();
                coverage = SampleTextureAlpha(slot, SurfaceUV(instanceMeta.Load(address+MetaUvOffset),query.CandidatePrimitiveIndex(),float3(1.0-b.x-b.y,b)));
            }
            if (coverage < 0.02) continue;
            const uint tri = instanceMeta.Load(address) + query.CandidatePrimitiveIndex();
            const float3 normal = TriangleNormal(tri,query.CandidateObjectToWorld3x4(),ray.Direction);
            // Parallel-sided pane. The exiting ray is parallel to the incident
            // ray and displaced by its refracted path through the glass.
            float3 offset = GlassExitOffset(ray.Direction,normal,optics) *
                smoothstep(0.02,0.28,coverage);
            // Candidates arrive in traversal order. Retain the nearest two
            // distinct sheets without counting a laminated back face twice.
            if (paneT < nearestPane)
            {
                if (layered && nearestPane-paneT > 0.02)
                {
                    secondPane = nearestPane;
                    secondShift = shift;
                    secondMoving = movingPane;
                }
                nearestPane = paneT;
                shift = offset;
                movingPane = rigid;
            }
            else if (paneT-nearestPane > 0.02)
            {
                secondPane = paneT;
                secondShift = offset;
                secondMoving = rigid;
            }
            continue;
        }
        if ((!(giMode & RasterIndependent) && coarse && query.CandidateTriangleRayT() > 25.0) ||
            AcceptCandidateAlpha(query.CandidateInstanceID(), query.CandidatePrimitiveIndex(), query.CandidateTriangleBarycentrics(), query.WorldRayDirection(),query.CandidateTriangleRayT()))
            query.CommitNonOpaqueTriangleHit();
    }
    if (query.CommittedStatus() != COMMITTED_TRIANGLE_HIT) return false;
    if (panes && layered && secondPane + 0.015 < query.CommittedRayT())
    {
        shift += secondShift;
        movingPane = movingPane || secondMoving;
    }
    if (panes && nearestPane + 0.015 < query.CommittedRayT() && dot(shift,shift) > 1e-6)
    {
        surfaceHit.shift = shift;
        surfaceHit.moving = movingPane;
        ray.Origin += shift;
        ray.TMin = nearestPane + 0.001;
        query.TraceRayInline(scene, rayFlags, solidMask, ray);
        while (query.Proceed())
            if (query.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE &&
                AcceptCandidateAlpha(query.CandidateInstanceID(), query.CandidatePrimitiveIndex(), query.CandidateTriangleBarycentrics(), query.WorldRayDirection(),query.CandidateTriangleRayT()))
                query.CommitNonOpaqueTriangleHit();
        if (query.CommittedStatus() != COMMITTED_TRIANGLE_HIT) return false;
    }

    surfaceHit.t = query.CommittedRayT();
    surfaceHit.front = query.CommittedTriangleFrontFace();
    surfaceHit.instanceId = query.CommittedInstanceID();
    surfaceHit.primitiveId = query.CommittedPrimitiveIndex();
    surfaceHit.bary = query.CommittedTriangleBarycentrics();
    surfaceHit.local = mul(query.CommittedWorldToObject3x4(),float4(ray.Origin + ray.Direction*surfaceHit.t,1.0));
    transform = query.CommittedObjectToWorld3x4();
    if (solidMask == CameraMask && (giMode & RasterIndependent)) PreferFacingSide(ray,transform,surfaceHit);
    return true;
}

float3x4 InstanceTransform(uint instanceId)
{
    uint base = instanceId * MetaStride + MetaCurrent;
    return float3x4(asfloat(instanceMeta.Load4(base)),asfloat(instanceMeta.Load4(base+16u)),
        asfloat(instanceMeta.Load4(base+32u)));
}

bool EvaluateSurface(RayDesc ray, bool coarse, SurfaceHit surfaceHit, float3x4 transform, out HitInfo info, float coneWidth = 0.0)
{
    info = (HitInfo)0;
    info.t = surfaceHit.t;
    info.frontFace = surfaceHit.front;
    info.paneOffset = surfaceHit.shift;
    info.dynamic = surfaceHit.moving;
    ray.Origin += surfaceHit.shift;
    return ResolveMaterial(ray,coarse,info,surfaceHit.instanceId,surfaceHit.primitiveId,surfaceHit.bary,
        transform,surfaceHit.local,coneWidth);
}

bool TraceMaterial(RayDesc ray, uint rayFlags, bool coarse, out HitInfo info, bool bend = false,
    uint solidMask = WorldMask)
{
    SurfaceHit surfaceHit;
    float3x4 transform;
    if (IntersectMaterial(ray,rayFlags,coarse,bend,surfaceHit,transform,solidMask))
        return EvaluateSurface(ray,coarse,surfaceHit,transform,info);
    info = (HitInfo)0;
    info.t = -1.0;
    return false;
}

// Thin panes have their own TLAS mask. Multiplicative absorption is independent
// of candidate order. A pane behind the first opaque surface cannot colour it.
struct VehiclePane
{
    uint instanceId;
    float t;
    float3 normal;
    float weight;
    float3 diffuse; // premultiplied surface reflectance
    float4 motion;
};

float3 PanePigment(uint address, uint primitiveId, float2 bary, float3 colour)
{
    uint colorBase = instanceMeta.Load(address+MetaColorOffset);
    uint surfaceFlags = instanceMeta.Load(address+MetaSurface);
    if (colorBase && !(surfaceFlags & (4u | 128u)))
    {
        uint3 c = surfaceUvs.Load3(colorBase*4u + primitiveId*12u);
        colour *= UnpackRgba8(c.x).rgb*(1.0-bary.x-bary.y) +
                  UnpackRgba8(c.y).rgb*bary.x + UnpackRgba8(c.z).rgb*bary.y;
    }
    if (surfaceFlags & 64u) colour *= UnpackRgba8(instanceMeta.Load(address+MetaTint)).rgb;
    return saturate(colour);
}

float3 PaneDiffuseLight(float3 diffuse, float paneT, float sourceT, float sourceTransmission)
{
    float visibility = sourceT > 0.0 && sourceT < paneT ? sourceTransmission : 1.0;
    return diffuse*ambientColor*ambientScale*visibility;
}

// Gather transmission to the endpoint and an optional nearer emitter in
// one traversal. A far pane can arrive before any of the near candidates.
float3 TracePaneLayers(RayDesc ray, float limit, uint mask, bool captureVehicle, out VehiclePane pane,
    bool captureAll, float sourceLimit, out float3 sourceTint, bool captureDiffuse = false)
{
    pane = (VehiclePane)0;
    sourceTint = 1.0;
    ray.TMax = min(ray.TMax, limit);
    if (ray.TMax <= ray.TMin) return 1.0;
    if (!(mask & ~(8u | StorefrontMask)) && EmptySegment(ray,0u)) return 1.0;
    RayQuery<RAY_FLAG_FORCE_NON_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    q.TraceRayInline(paneScene, RAY_FLAG_NONE, mask, ray);
    float3 through = 1.0;
    bool capture = captureAll || captureVehicle || captureDiffuse;
    bool complete = false, sourceComplete = sourceLimit <= 0.0;
    while (q.Proceed())
    {
        if (q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE) continue;
        bool beforeSource = !sourceComplete && q.CandidateTriangleRayT() <= sourceLimit;
        // Traversal order is arbitrary. Even an extinguished path can
        // still encounter a nearer reflective sheet.
        if (complete && !beforeSource && (!capture || (pane.t > 0.0 && q.CandidateTriangleRayT() >= pane.t))) continue;
        uint address = q.CandidateInstanceID() * MetaStride;
        uint slot = instanceMeta.Load(address + MetaDiffuseTexSlot);
        float4 texel = float4(0.7,0.83,0.88,0.22);
        if (slot)
        {
            uint uvBase = instanceMeta.Load(address + MetaUvOffset);
            float2 b = q.CandidateTriangleBarycentrics();
            texel = SampleTextureRGBA(slot, SurfaceUV(uvBase,q.CandidatePrimitiveIndex(),float3(1.0-b.x-b.y,b)));
        }
        // Each candidate is a thin sheet. Incidence increases both the
        // optical thickness of the tint and reflection at the interface.
        float coverage = saturate(texel.a);
        if (coverage <= 0.005) continue;
        uint tri = instanceMeta.Load(address) + q.CandidatePrimitiveIndex();
        float3 normal = TriangleNormal(tri,q.CandidateObjectToWorld3x4(),ray.Direction);
        bool eligiblePane = captureAll || (captureVehicle && (instanceMeta.Load(address + MetaAlbedoAndFlags) & 0x04000000u));
        if (eligiblePane)
        {
            float3 smoothN = ShadingNormal(instanceMeta.Load(address+MetaMotionAndNormals)>>1u,q.CandidatePrimitiveIndex(),
                q.CandidateTriangleBarycentrics(),q.CandidateObjectToWorld3x4(),ray.Direction,normal,0.5);
            // Keep the reflection above the actual sheet near silhouettes.
            if (dot(reflect(ray.Direction,smoothN),normal) > 0.0) normal = smoothN;
        }
        float cosine = saturate(-dot(ray.Direction,normal));
        float4 optics = PaneOptics(address,(instanceMeta.Load(address+MetaAlbedoAndFlags) & 0x04000000u) != 0u);
        float cosInside = sqrt(max(0.01,1.0 - (1.0-cosine*cosine)/(optics.y*optics.y)));
        float r = (optics.y-1.0)/(optics.y+1.0);
        float fresnel = optics.y == 1.0 ? 0.0 : lerp(r*r,1.0,pow(1.0-cosine,5.0));
        // A pigmented sheet reflects at the front interface even over
        // clear parts of the print. Split the remaining energy between
        // diffuse pigment and the clear two-interface path.
        bool pigmented = optics.w > 0.0;
        float sheetReflection = 2.0*fresnel/(1.0+fresnel);
        float3 attenuation;
        if (pigmented)
            attenuation = (1.0-coverage)*(1.0-sheetReflection);
        else
        {
            float3 tint = pow(0.55 + 0.45*saturate(texel.rgb), optics.z/cosInside);
            attenuation = lerp(1.0, tint*(1.0-sheetReflection), coverage);
        }
        // The transmission already pays for both interfaces. Return the
        // reflected share of the nearest pane to the camera or paint ray.
        if ((eligiblePane || captureDiffuse) && (pane.t == 0.0 || q.CandidateTriangleRayT() < pane.t))
        {
            pane.instanceId = q.CandidateInstanceID();
            pane.t = q.CandidateTriangleRayT();
            pane.normal = normal;
            pane.motion = 0;
            uint2 stamp = instanceMeta.Load2(address + MetaMotionFrame);
            if (eligiblePane && stamp.x == frame && (stamp.y & 1u))
            {
                float3 world = ray.Origin + pane.t * ray.Direction;
                float3 objectPoint = mul(q.CandidateWorldToObject3x4(), float4(world,1));
                float4 local = float4(PreviousPose(objectPoint,instanceMeta.Load(address+MetaPoseDeltaOffset),
                    q.CandidatePrimitiveIndex(),q.CandidateTriangleBarycentrics()),1);
                float3 prev = float3(dot(asfloat(instanceMeta.Load4(address+MetaPrevious)),local),
                    dot(asfloat(instanceMeta.Load4(address+MetaPrevious+16u)),local), dot(asfloat(instanceMeta.Load4(address+MetaPrevious+32u)),local));
                if (length(prev-world) < 8.0) pane.motion = float4(prev-world,1);
            }
            pane.weight = eligiblePane ? (pigmented ? lerp(sheetReflection,fresnel,coverage) : coverage*sheetReflection) : 0.0;
            pane.diffuse = 0.0;
            if (pigmented)
                pane.diffuse = PanePigment(address,q.CandidatePrimitiveIndex(),q.CandidateTriangleBarycentrics(),
                    texel.rgb) * (coverage*(1.0-fresnel));
        }
        if (!complete)
        {
            through *= attenuation;
            complete = RadiancePeak(through) < 0.001;
        }
        if (beforeSource)
        {
            sourceTint *= attenuation;
            sourceComplete = RadiancePeak(sourceTint) < 0.001;
        }
        if (complete && sourceComplete && !capture) break;
    }
    return through;
}

float3 TracePanes(RayDesc ray, float limit, uint mask, bool captureVehicle, out VehiclePane pane, bool captureAll = false)
{
    float3 unused;
    return TracePaneLayers(ray,limit,mask,captureVehicle,pane,captureAll,0.0,unused);
}

float3 PaneTransmission(RayDesc ray, float limit, uint mask)
{
    VehiclePane unused;
    return TracePanes(ray, limit, mask, false, unused);
}

float3 PaneTransmission(RayDesc ray, float limit)
{
    return PaneTransmission(ray,limit,8u);
}

// The caller filters the common path to the nearest source. Start at the
// next representable positive distance so a shared endpoint is tinted once.
float3 BetweenEmitters(RayDesc ray, float nearT, float farT, uint mask)
{
    ray.TMin = asfloat(asuint(nearT) + 1u);
    ray.TMax = min(ray.TMax,farT);
    if (mask == 0u || ray.TMax <= ray.TMin) return 1.0;
    return PaneTransmission(ray,ray.TMax,mask);
}

float3 PanePair(RayDesc ray, float reach, float source, float transmission, uint mask, out float3 sourceTint,
    out float3 surfaceLight)
{
    // Opaque coverage hides the background. The emission pass already
    // filtered the intervals between visible sources.
    if (transmission == 0.0 && source > 0.0) reach = min(reach,source);
    VehiclePane pane;
    bool separate = source > 0.0 && source < reach;
    float3 through = TracePaneLayers(ray,reach,mask,false,pane,false,separate ? source : 0.0,sourceTint,true);
    surfaceLight = PaneDiffuseLight(pane.diffuse,pane.t,source,transmission);
    if (!separate) sourceTint = through;
    return through;
}

// Estimate the change in beam area across a curved windshield. Flat
// panes have constant lateral displacement and exactly unit gain.
float3 SunThroughGlass(RayDesc ray)
{
    bool focus = !(qualityFlags & 65536u) && budgetPressure < 0.35;
    VehiclePane center;
    float3 transmission = TracePanes(ray,ray.TMax,8u,focus,center);
    if (center.t <= 0.04 || center.t > 3.0 || center.weight < 0.003) return transmission;
    float3 d = ray.Direction;
    float3 u = normalize(cross(abs(d.z)<0.95 ? float3(0,0,1) : float3(0,1,0),d));
    float3 v = cross(d,u);
    float2 optics = PaneOptics(center.instanceId*MetaStride,true).xy;
    float3 shift = GlassExitOffset(d,center.normal,optics);
    float3 basis[2] = {u,v};
    float3 dx = u, dy = v;
    [loop] for (uint j=0u; j<2u; ++j)
    {
        RayDesc side = ray;
        side.Origin += 0.045*basis[j];
        side.TMax = min(ray.TMax,center.t+0.12);
        VehiclePane other;
        TracePanes(side,side.TMax,8u,true,other);
        if (!other.t || other.instanceId != center.instanceId || abs(other.t-center.t)>0.12 ||
            dot(center.normal,other.normal)<0.85) return transmission;
        float3 change = (GlassExitOffset(d,other.normal,optics)-shift)/0.045;
        if (j == 0u) dx += change;
        else dy += change;
    }
    float area = dot(cross(dx,dy),d);
    return transmission * lerp(1.0,rcp(clamp(area,0.87,1.15)),saturate(center.weight*12.0));
}

float3 InspectHit(HitInfo hit, float3 shaded)
{
    if (debugView == 1u) return hit.albedo;
    if (debugView == 2u) return hit.worldNormal * 0.5 + 0.5;
    if (debugView == 3u) return float3(hit.roughness, hit.specular * 4.0, hit.dynamic ? 1.0 : 0.0);
    if (debugView == 4u) return hit.textured ? float3(0.08,0.7,0.2) : float3(1,0,0.6);
    if (debugView == 5u) return frac(float3(0.31,0.53,0.73) * float(firstbithigh(hit.family | 1u) + 1));
    return shaded;
}

// Only track the direct lighting of the current primary receiver. Do not
// propagate a change seen by a probe, fog ray or distant reflection.
static bool gTrackBlockers = false, gMovingBlocker = false;
void TrackBlocker(uint id, uint primitiveId = 0u, float2 bary = float2(0,0), bool queryHit = false)
{
    if (!gTrackBlockers || gMovingBlocker) return;
    uint address = id*MetaStride;
    uint2 stamp = instanceMeta.Load2(address+MetaMotionFrame);
    if (stamp.x != frame || !(stamp.y & 1u)) return;
    if (queryHit)
    {
        uint pose = instanceMeta.Load(address+MetaPoseDeltaOffset);
        if (pose && !(pose & 0x80000000u))
        {
            float3 delta = PreviousPose(float3(0,0,0),pose,primitiveId,bary);
            if (dot(delta,delta)>1e-8) { gMovingBlocker = true; return; }
        }
    }
    [unroll] for (uint row=0u;row<3u;++row)
    {
        float4 old = asfloat(instanceMeta.Load4(address+MetaPrevious+16u*row));
        float4 current = asfloat(instanceMeta.Load4(address+MetaCurrent+16u*row));
        float4 delta = old-current;
        if (dot(delta,delta)>1e-8) gMovingBlocker = true;
    }
}

bool QueryBlocker(float3 origin, float3 dir, float maxDist, out bool building, out uint key, float minT = 0.04)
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
    // Keep one traversal for both flags. Independent cameras always test
    // cutouts, including for distant shadow origins.
    float3 toEye = origin - EyePosition();
    uint extraFlags = (!(giMode & RasterIndependent) && dot(toEye,toEye) > 35.0*35.0) ? RAY_FLAG_FORCE_OPAQUE : RAY_FLAG_NONE;
    RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> masked;
    masked.TraceRayInline(shadowScene, extraFlags, WorldMask, ray);
    while (masked.Proceed())
    {
        if (masked.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE &&
            ((!(giMode & RasterIndependent) && masked.CandidateTriangleRayT() > 18.0) ||
                AcceptCandidateAlpha(masked.CandidateInstanceID(), masked.CandidatePrimitiveIndex(), masked.CandidateTriangleBarycentrics(), masked.WorldRayDirection(),masked.CandidateTriangleRayT())))
            masked.CommitNonOpaqueTriangleHit();
    }
    if (masked.CommittedStatus() != COMMITTED_TRIANGLE_HIT) return false;
    uint instanceId = masked.CommittedInstanceID();
    TrackBlocker(instanceId,masked.CommittedPrimitiveIndex(),masked.CommittedTriangleBarycentrics(),true);
#ifdef DXR_RASTER
    if (WaveIsFirstLane() && rasterCounts[GeometryHeader]) ReportGeometry(instanceMeta.Load(instanceId*MetaStride),3u);
#endif
    uint info = instanceMeta.Load(instanceId * MetaStride + MetaBlockerInfo);
    building = (info & 1u) != 0u;
    if (info >> 1u) key = 1u + 4u*instanceId + (masked.CommittedPrimitiveIndex() & 3u);
    return true;
}

bool TraceShadowCaster(float3 origin, float3 dir, float maxDist, out bool building)
{
    uint key;
    return QueryBlocker(origin,dir,maxDist,building,key);
}

bool TraceShadowAny(float3 origin, float3 dir, float maxDist)
{
    bool unused;
    return TraceShadowCaster(origin, dir, maxDist, unused);
}

// Persistent world-space radiance cache (0.25 m road cells, 0.5 m elsewhere, quantized normal, symmetric 6:6:6 HDR)
static const uint3 RadiancePrimes = uint3(73856093u,19349663u,83492791u);

uint RadianceSurface(uint slot, float3 normal, bool frontFace)
{
    const int3 nb = clamp(int3(round(normal * 2.0)), -2, 2);
    const uint normalId = uint(nb.x + 2) + uint(nb.y + 2) * 5u + uint(nb.z + 2) * 25u;
    return Hash(slot * 65537u + normalId * 17u + (frontFace ? 0x9e3779b9u : 0u));
}

uint RadianceKey(int3 cell, uint slot, float3 normal, bool frontFace)
{
    uint3 xyz = asuint(cell) * RadiancePrimes;
    return Hash(xyz.x ^ xyz.y ^ xyz.z ^ RadianceSurface(slot, normal, frontFace));
}

// Both caches interpolate four corners. Sort axis steps with the fractions
// so equal coordinates retain XYZ order for either address representation.
void SortCacheAxes(inout float3 f, inout uint3 stride)
{
    if (f.x < f.y) { f.xy = f.yx; stride.xy = stride.yx; }
    if (f.y < f.z) { f.yz = f.zy; stride.yz = stride.zy; }
    if (f.x < f.y) { f.xy = f.yx; stride.xy = stride.yx; }
}

uint2 RadianceTexel(uint key)
{
    return uint2((key & 1023u) * 2u, (key >> 10) & 1023u);
}

uint RadianceTag(uint key)
{
    return 1u + (key >> 20);
}

void StoreRadiance(uint key, float3 color)
{
    const uint2 at = RadianceTexel(key);
    const uint old = radianceCache[at];
    const uint last = radianceCache[at + uint2(1u, 0u)];
    if ((old >> 18) == RadianceTag(key) && last != 0u && frame + 1u - last < 8u)
    {
        if (last == frame + 1u) return;
        const float3 rgbOld = float3(old & 63u, (old >> 6) & 63u, (old >> 12) & 63u) / 63.0;
        const float3 previous = UnpackCacheHdr(rgbOld) * 4.0;
        // A newly cast shadow or a change of light colour invalidates the old estimate.
        const float delta = RadiancePeak(abs(previous - color)) / (0.08 + max(RadiancePeak(previous), RadiancePeak(color)));
        color = lerp(color, previous, 0.65 * (1.0 - smoothstep(0.15, 0.55, delta)));
    }
    const float3 encoded = PackCacheHdr(color * 0.25);
    const uint3 rgb = uint3(round(saturate(encoded) * 63.0));
    const uint packed = (RadianceTag(key) << 18) | (rgb.b << 12) | (rgb.g << 6) | rgb.r;
    uint unused;
    InterlockedExchange(radianceCache[at], packed, unused);
    InterlockedExchange(radianceCache[at + uint2(1u, 0u)], frame + 1u, unused);
}

bool ReadRadiance(uint key, out float3 color, uint lifetime)
{
    CountEvent(7);
    const uint2 at = RadianceTexel(key);
    const uint packed = radianceCache[at];
    const uint stored = radianceCache[at + uint2(1u, 0u)];
    if (stored == 0u || frame + 1u - stored > lifetime || (packed >> 18) != RadianceTag(key))
    {
        color = 0.0;
        return false;
    }
    const float3 rgb = float3(packed & 63u, (packed >> 6) & 63u, (packed >> 12) & 63u) * (1.0 / 63.0);
    CountEvent(6);
    color = UnpackCacheHdr(rgb) * 4.0;
    return true;
}

// Use the same directional energy correction in direct evaluation and
// in the importance-sampled continuation of the corresponding GGX lobe.
float3 GgxEnergy(float3 f0, float roughness, float nv)
{
    float ess = saturate(1.0 - roughness * (0.28 + 0.45 * (1.0 - nv) * (1.0 - nv)));
    return 1.0 + f0 * (rcp(max(ess, 0.35)) - 1.0) * (0.65 * roughness);
}

// GGX highlight with height-correlated Smith visibility and Schlick Fresnel (from FEAR rt_trace.hlsl)
float3 GgxHighlight(float3 normal, float3 view, float3 toLight, float3 f0, float roughness)
{
    const float3 l = normalize(toLight);
    const float3 h = normalize(l + view);
    const float nl = saturate(dot(normal, l));
    const float nv = saturate(dot(normal, view));
    if (nl <= 0.0 || nv <= 0.0) return 0.0;
    const float nh = saturate(dot(normal, h));
    const float vh = saturate(dot(view, h));
    const float a = max(roughness * roughness, 0.004);
    const float a2 = a * a;
    const float q = nh * nh * (a2 - 1.0) + 1.0;
    const float d = a2 / (3.14159265 * q * q);
    const float vis = 0.5 / (nl * sqrt(nv * nv * (1.0 - a2) + a2) + nv * sqrt(nl * nl * (1.0 - a2) + a2));
    const float3 fresnel = f0 + (1.0 - f0) * pow(1.0 - vh, 5.0);
    return min(d * vis, 32.0) * fresnel * GgxEnergy(f0,roughness,nv) * nl;
}

// A dielectric film over the base material. Each crossing removes the
// reflected energy from the base layer, including at grazing angles.
float CoatFresnel(HitInfo hit, float cosine)
{
    // Below unity the weight is fractional coverage. Above unity raise
    // normal-incidence reflectance while retaining the grazing limit.
    float f0 = 0.04*max(1.0,hit.coatStrength);
    return saturate(hit.coatStrength)*lerp(f0,1.0,pow(1.0-saturate(cosine),5.0));
}
float CoatRoughness(HitInfo hit)
{
    if (hit.coatCode) return max(0.035,float(hit.coatCode-1u)/30.0);
    return clamp(0.025+hit.roughness*0.18,0.035,0.16);
}
float SpecularRoughness(HitInfo hit)
{
    if (!(hit.family & 2048u)) return hit.roughness;
    return lerp(hit.roughness,min(hit.roughness,CoatRoughness(hit)),saturate(hit.coatStrength));
}
float CoatTransmission(HitInfo hit, float3 n, float3 view, float3 l)
{
    if (!(hit.family & 2048u)) return 1.0;
    return (1.0-CoatFresnel(hit,dot(n,view)))*(1.0-CoatFresnel(hit,dot(n,l)));
}
float3 ClearcoatLobe(HitInfo hit, float3 view, float3 toLight)
{
    if (!(hit.family & 2048u)) return 0.0;
    float f0 = 0.04*max(1.0,hit.coatStrength);
    return saturate(hit.coatStrength)*GgxHighlight(hit.worldNormal,view,toLight,f0.xxx,CoatRoughness(hit));
}

// Subsurface scattering wrap + rim bleed for skin materials (hit.family & 1).
float3 SkinSubsurface(float3 normal, float3 viewDir, float3 lightDir, float3 lightRad, float3 albedo)
{
    const float nl = dot(normal, lightDir);
    const float bleed = smoothstep(-0.35, 0.25, nl) * (1.0 - smoothstep(0.0, 0.55, nl));
    const float rim = pow(saturate(dot(-lightDir, viewDir)), 3.0) * (1.0 - saturate(abs(dot(normal, viewDir))));
    return albedo * lightRad * (bleed * float3(0.42, 0.14, 0.08) + rim * float3(0.28, 0.08, 0.04));
}

// Only aggregate uses world cells. Smooth finishes without flakes get no granular lobe.
float MicroGlint(float3 worldPos, float3 normal, float3 viewDir, float3 lightDir, uint family, uint flakes)
{
    const bool isRoad = (family & 8388608u) != 0u;
    if (!isRoad && !flakes) return 0.0;
    const float dist = length(worldPos - eyePosition.xyz);
    const float fade = 1.0 - smoothstep(8.0, 45.0, dist);
    if (fade <= 0.001) return 0.0;
    const float nl = dot(normal, lightDir);
    if (nl <= 0.05) return 0.0;
    if (flakes)
    {
        float3 hv = lightDir+viewDir;
        float nh = saturate(dot(normal,hv)*rsqrt(max(dot(hv,hv),1e-6)));
        return float(flakes-1u)*nl*(0.035+0.32*pow(nh,36.0));
    }
    const float freq = 28.0;
    const int3 cell = int3(floor(worldPos * freq));
    const uint h = Hash(asuint(cell.x) ^ Hash(asuint(cell.y) ^ Hash(asuint(cell.z) + 0x9e3779b9u)));
    const float3 j = float3(h & 1023u, (h >> 10u) & 1023u, (h >> 20u) & 1023u) * (1.0 / 511.5) - 1.0;
    const float3 microN = normalize(normal + j * (0.28));
    const float3 halfVec = normalize(lightDir + viewDir);
    const float sparkle = pow(saturate(dot(microN, halfVec)), 96.0);
    const float gain = lerp(0.18, 0.95, saturate(surfaceWetness.x));
    return sparkle * fade * gain * saturate(nl * 2.0);
}

struct NeeTriangle
{
    float3 p; float gain;
    float3 u; float area;
    float3 v; float radius;
};

StructuredBuffer<NeeTriangle> neeTriangles : register(t32);

// Eight lamp words and two opaque triangle hints per cluster. RebuiltLight
// is shared by reflections and diffuse hits. Never cache view-dependent RGB.
RWStructuredBuffer<uint> sharedLightGrid : register(u31);

uint ClusterBase(uint3 cell)
{
    return 10u * (cell.x + 32u * (cell.y + 32u * cell.z));
}

float3 ClusterOrigin()
{
    return float3(gridOrigin.xy, eyePosition.z - 32.0);
}

// Only surface lighting uses this grid. Spot attenuation reaches zero
// at squared normalized distance 1 - sqrt(1/3). Leave a rounding margin.
bool ReachesCluster(uint i, float3 center, float3 extent)
{
    // A paired beam can reach the receiver from either aperture.
    extent.xy += abs(lights[i].halfSpacing);
    float3 d = max(0.0,abs(lights[i].position-center)-extent);
    float inv = lights[i].inverseRadius;
    const uint kind = lights[i].flags;
    const bool refine = !(qualityFlags & 67108864u);
    const bool pointFill = refine && (kind & (LightFlagFill | LightFlagWrappedFill | LightFlagSpot |
        ((hybridInfo.x & HybridVolumes) ? 0u : (LightFlagWindow | LightFlagOutdoorFill)))) == LightFlagFill;
    float limit = ((kind & LightFlagSpot) || pointFill) ? 0.423 : 1.0001;
    const float nearestSq = dot(d,d);
    if (nearestSq*inv*inv > limit) return false;
    // The largest axial projection and shortest distance bound the
    // cosine everywhere inside the expanded box. Fill lobes have no cone.
    if (refine && (kind & (LightFlagSpot | LightFlagFill | LightFlagWindow | LightFlagOutdoorFill)) == LightFlagSpot &&
        lights[i].outerCos >= 0.0)
    {
        float3 axis = lights[i].direction;
        float axial = dot(center-lights[i].position,axis) + dot(abs(axis),extent) + 0.002;
        if (axial < 0.0 || axial*axial < nearestSq * lights[i].outerCos * lights[i].outerCos) return false;
    }
    return true;
}

// The inner 48 m spans the entire camera tile and a 12 m border.
// Its 1.5 m cells divide each 24 m light mask exactly. Keep the same
// submission/tree order and conservative falloff tests at both resolutions.
uint ClusterTile(uint3 cell)
{
    uint2 xy = cell.z >= 8u ? (cell.xy+120u)/16u : cell.xy/2u;
    return xy.y*16u+xy.x;
}

float3 ClusterCenter(uint3 cell)
{
    if (cell.z < 8u) return ClusterOrigin() + (float3(cell)+0.5)*float3(12,12,8);
    return float3(gridOrigin.xy+180.0,eyePosition.z-8.0) +
        (float3(cell.xy,cell.z-8u)+0.5)*float3(1.5,1.5,2.0);
}

float3 ClusterExtent(uint3 cell)
{
    return cell.z < 8u ? float3(6.02,6.02,4.02) : float3(0.77,0.77,1.02);
}

uint ClusterLightMask(uint3 cell, uint word)
{
    uint mask = 0u;
    if (word*32u < lightCount)
    {
        uint coarse = ClusterTile(cell) * 2u;
        uint bits = lightMasks[coarse + (word >> 2u)][word & 3u];
        float3 center = ClusterCenter(cell);
        [loop]
        while (bits)
        {
            uint bit = firstbitlow(bits);
            bits &= bits-1u;
            uint i = word*32u + bit;
            if (i >= lightCount) break;
            if (ReachesCluster(i,center,ClusterExtent(cell))) mask |= 1u << bit;
        }
    }
    return mask;
}

bool DenseLightCell(uint key)
{
    return (denseLightCells[key >> 7u][(key >> 5u) & 3u] & (1u << (key & 31u))) != 0u;
}

// Both headers select nonempty lamp words. Dense bits address positions
// in depth-first tree order, sparse bits address submission indices.
static const uint ClusterHeaders = 32u*32u*16u*10u;
// Four extra words per cluster form a world-aligned 64 x 64 x 8
// ring of 4 m cells. Aliases only replace hints, never visibility.
static const uint SunHints = 32u*32u*16u*11u;
uint SunHintIndex(float3 origin)
{
    uint3 xyz = uint3(int3(floor(origin / 4.0))) & uint3(63,63,7);
    return SunHints + xyz.x + 64u*(xyz.y + 64u*xyz.z);
}
static const uint DenseCluster = 0x80000000u;

uint ClusterLeafMask(float3 center, uint firstLeaf)
{
    uint mask = 0u;
    [loop]
    for (uint bit = 0u; bit < 32u; ++bit)
    {
        uint node = 64u + firstLeaf + bit;
        float4 low = lightNodes[2u * node];
        float4 high = lightNodes[2u * node + 1u];
        // Expand each leaf box by the cluster half extents and the same
        // rounding margin as ReachesCluster. Receivers retest exact bounds.
        float3 d = max(0.0, max(low.xyz - center, center - high.xyz) - float3(6.02,6.02,4.02));
        if (low.w > 0.0 && dot(d,d) * high.w * high.w <= 1.0001)
            mask |= 1u << bit;
    }
    return mask;
}

[numthreads(8,8,1)]
void BuildLightGrid(uint3 id : SV_DispatchThreadID)
{
    if (gridState != 2u && id.z < 8u && !(qualityFlags & 4194304u))
    {
        uint at = SunHints + 4u*(id.x + 32u*(id.y + 32u*id.z));
        [unroll] for (uint j = 0; j < 4u; ++j) sharedLightGrid[at+j] = 0u;
    }
    if (disabledOptimizations & 4096u)
    {
        uint word = id.z & 7u;
        uint3 cell = uint3(id.xy, id.z >> 3u);
        uint base = ClusterBase(cell);
        if (gridState != 2u && word < 2u) sharedLightGrid[base+8u+word] = 0u;
        sharedLightGrid[base+word] = ClusterLightMask(cell,word);
        return;
    }

    uint base = ClusterBase(id);
    if (gridState != 2u)
    {
        sharedLightGrid[base+8u] = 0u;
        sharedLightGrid[base+9u] = 0u;
    }
    if (passOptions.z && DenseLightCell(ClusterTile(id)))
    {
        float3 center = ClusterCenter(id);
        // Expand each surviving leaf once per cluster. Preserve tree order
        // for reservoir sampling and never touch the two shadow hints.
        uint header = DenseCluster;
        uint word = 0u, mask = 0u;
        [unroll] for (uint halfIndex = 0u; halfIndex < 2u; ++halfIndex)
        {
            uint leaves = ClusterLeafMask(center, halfIndex * 32u);
            [loop] while (leaves)
            {
                uint leaf = firstbitlow(leaves) + halfIndex * 32u;
                leaves &= leaves - 1u;
                uint end = (leaf + 1u) * lightCount / 64u;
                [loop] for (uint j = leaf * lightCount / 64u; j < end; ++j)
                {
                    uint i = lightOrder[j >> 2u][j & 3u];
                    if (!ReachesCluster(i,center,ClusterExtent(id))) continue;
                    if ((j >> 5u) != word)
                    {
                        if (mask) sharedLightGrid[base+word] = mask;
                        word = j >> 5u;
                        mask = 0u;
                    }
                    header |= 1u << word;
                    mask |= 1u << (j & 31u);
                }
            }
        }
        if (mask) sharedLightGrid[base+word] = mask;
        sharedLightGrid[ClusterHeaders+base/10u] = header;
        return;
    }
    uint words = 0u;
    [loop]
    for (uint w = 0u; w*32u < lightCount; ++w)
    {
        uint mask = ClusterLightMask(id,w);
        if (!mask) continue;
        words |= 1u << w;
        sharedLightGrid[base+w] = mask;
    }
    sharedLightGrid[ClusterHeaders+base/10u] = words;
}

uint ClusterOffset(float3 pos)
{
    if (!gridState) return 0u;
    int3 cell = int3(floor((pos-ClusterOrigin())/float3(12,12,8)));
    if (any(cell < 0) || any(cell >= int3(32,32,8))) return 0u;
    return ClusterBase(uint3(cell))+1u;
}

bool OccludesSegment(uint key, float3 origin, float3 dir, float limit);

// 96 sun, 97 primary local, 98 diffuse, 99 glossy, 100 fill.
// Count actual inline queries separately from successful blocker reuse.
void CountShadowQuery(uint sourceId, uint category)
{
#ifdef DXR_RASTER
    if (hybridInfo.x & HybridCensus)
    {
        if (WaveActiveAllEqual(category)) FrameEvent(category);
        else InterlockedAdd(rasterCounts[FrameCounterBase+category],1u);
        LightSample(sourceId,5u);
    }
#endif
}
bool SecondaryShadow(float3 origin, float3 dir, float limit, uint kind, bool probePass, float minT = 0.04,
    uint sourceId = 256u, uint category = 96u)
{
    if (limit <= minT) return false;
    // Probes may run before the direct queue has populated sharedLightGrid.
    bool unusedBuilding;
    uint unusedKey;
#ifdef DXR_DIRECT_TRACE
#ifdef DXR_RASTER
    if (!probePass) { ProfileEvent(63u); CountShadowQuery(sourceId,category); }
#endif
    return QueryBlocker(origin,dir,limit,unusedBuilding,unusedKey,minT);
#else
    if (probePass) return QueryBlocker(origin,dir,limit,unusedBuilding,unusedKey,minT);
    uint offset = ClusterOffset(origin);
    uint slot = offset+7u+kind;
    uint key;
    if (offset)
    {
        CountEvent(50);
        InterlockedOr(sharedLightGrid[slot],0u,key);
        // Hints may come from another pass or frame. Test the current
        // transform, opaque face and both endpoints before accepting one.
        if (OccludesSegment(key,origin,dir,limit))
        {
#ifdef DXR_RASTER
            ProfileEvent(62u);
#endif
            CountEvent(51);
            return true;
        }
    }
    // Keep a single inline ray query for both grid hits and misses.
    bool building;
#ifdef DXR_RASTER
    ProfileEvent(63u);
    CountShadowQuery(sourceId,category);
#endif
    bool blocked = QueryBlocker(origin,dir,limit,building,key,minT);
    if (offset && key) InterlockedExchange(sharedLightGrid[slot],key,offset);
    return blocked;
#endif
}

// Moving shells need clearance from the deformed body. Static fixtures
// must see blockers only millimetres away from the receiver.
bool OccludedFill(LocalLight light, float3 pos, float3 n, bool probePass, uint sourceId)
{
    if (!(giMode & RasterIndependent) || !(light.flags & LightFlagOccludeFill)) return false;
    bool moving = (light.flags & LightFlagVehicle) != 0u;
    float bias = moving ? 0.012 : OriginBias(pos,0.0);
    float3 origin = pos+n*bias;
    float3 delta = light.position-origin;
    float d = length(delta);
    float gap = moving ? 0.09 : min(0.09,0.12*d);
    return SecondaryShadow(origin,delta/max(d,1e-4),d-gap,1u,probePass,moving ? 0.04 : bias*0.5,sourceId,100u);
}

// Outside the covered height range use the original XY list. IDs in
// tree leaves are reordered, so only intersect masks in source order.
uint HeightWord(float z, uint word)
{
    int slab = int(floor((z-eyePosition.z)*0.25+32.0));
    if (!(hybridInfo.x & HybridVolumes) || slab < 0 || slab >= 64) return 0xffffffffu;
    return heightMasks[uint(slab)*3u+(word>>2u)][word&3u];
}

uint4 SpatialGuides(uint index, float z)
{
    uint4 ids = neeCells[index];
    float anchor = floor(eyePosition.z/16.0)*16.0+8.0;
    int slab = int(floor((z-anchor)*0.125+4.0));
    if ((hybridInfo.x & HybridVolumes) && slab >= 0 && slab < 8)
    {
        uint bits = guideBands[index>>2u][index&3u];
        [unroll] for (uint j=0u;j<4u;++j)
            if (!(bits & (1u<<(j*8u+uint(slab))))) ids[j] = 0u;
    }
    return ids;
}

struct LightIterator
{
    uint cluster;
    uint pendingWords;
    uint cellBase;
    uint remaining;
    uint word;
    bool inGrid;
    bool tree, sampleTree;
    uint node;
    float3 position;
};

LightIterator BeginLights(float3 worldPos)
{
    const int2 cell = int2(floor((worldPos.xy - gridOrigin.xy) / 24.0));
    LightIterator iter = (LightIterator)0;
    iter.inGrid = all(cell >= 0) && all(cell < 16);
    iter.cellBase = uint(clamp(cell.y, 0, 15) * 16 + clamp(cell.x, 0, 15)) * 2u;
    uint key = iter.cellBase / 2u;
    iter.tree = passOptions.z && (!iter.inGrid || DenseLightCell(key));
    iter.node = 1;
    iter.position = worldPos;
    return iter;
}

LightIterator BeginSurfaceLights(float3 pos, bool primary = false)
{
    LightIterator iter = BeginLights(pos);
    bool legacy = (disabledOptimizations & 4096u) != 0u;
    if (!iter.inGrid || (legacy && (primary || iter.tree))) return iter;
    uint offset = ClusterOffset(pos);
    if (!offset) return iter;
    if (!legacy && lightCount >= 16u)
    {
        float3 relative = pos - float3(gridOrigin.xy+180.0,eyePosition.z-8.0);
        int3 fine = int3(floor(relative/float3(1.5,1.5,2.0)));
        if (all(fine >= 0) && all(fine < int3(32,32,8)))
            offset = ClusterBase(uint3(fine.xy,fine.z+8))+1u;
    }
    uint base = offset - 1u;
    if (legacy)
        iter.pendingWords = (1u << ((lightCount+31u)/32u))-1u;
    else
    {
        uint header = sharedLightGrid[ClusterHeaders+base/10u];
        // Fall back to the original iterator if the two grid resolutions
        // rounded to different cell types at a boundary.
        if (iter.tree != ((header & DenseCluster) != 0u)) return iter;
        iter.pendingWords = header & 255u;
    }
    iter.cluster = offset;
    return iter;
}

// Stackless depth-first walk. Skip a subtree only when even the nearest
// point, brightest lamp and longest reach cannot meet the requested power.
// Normal lighting asks for every nonzero light. Fog can tighten the cutoff.
bool NextLight(inout LightIterator iter, out uint index, float threshold = 0.0, uint fogSlice = 9u)
{
    index = 0u;
    if (iter.tree && !iter.cluster)
    {
        [loop]
        while (!iter.remaining)
        {
            uint node = iter.node;
            if (!node) return false;
            float4 low = lightNodes[2u * node];
            float4 high = lightNodes[2u * node + 1u];
            float3 delta = max(0.0, max(low.xyz - iter.position, iter.position - high.xyz));
            float range = saturate(1.0 - dot(delta,delta) * high.w * high.w);
            bool visit = low.w * range * range > threshold;
            if (visit && node < 64u)
            {
                iter.node = 2u * node;
                continue;
            }
            // Climb past completed right children to the next sibling.
            uint ancestor = node >> firstbitlow(~node);
            iter.node = ancestor == 0u ? 0u : ancestor + 1u;
            if (visit)
            {
                uint leaf = node - 64u;
                iter.word = leaf * lightCount / 64u;
                iter.remaining = (leaf + 1u) * lightCount / 64u - iter.word;
            }
        }
        uint offset = iter.word++;
        --iter.remaining;
        index = lightOrder[offset >> 2u][offset & 3u];
        return true;
    }
    [loop]
    while (iter.remaining == 0u)
    {
        if (fogSlice < 9u)
        {
            if (!iter.pendingWords) return false;
            uint w = firstbitlow(iter.pendingWords);
            iter.pendingWords &= iter.pendingWords-1u;
            iter.word = w;
            iter.remaining = lightMasks[iter.cellBase + (w >> 2u)][w & 3u] &
                fogHeightMasks[2u*fogSlice + (w >> 2u)][w & 3u];
        }
        else if (iter.cluster)
        {
            if (!iter.pendingWords) return false;
            iter.word = firstbitlow(iter.pendingWords);
            iter.pendingWords &= iter.pendingWords-1u;
            iter.remaining = sharedLightGrid[iter.cluster-1u+iter.word];
            if (iter.sampleTree) iter.remaining &= ~proposalMasks[iter.word>>2u][iter.word&3u];
        }
        else
        {
            if (iter.word * 32u >= lightCount) return false;
            iter.remaining = iter.inGrid ? lightMasks[iter.cellBase + (iter.word >> 2)][iter.word & 3u] : 0xffffffffu;
            iter.remaining &= HeightWord(iter.position.z,iter.word);
        }
        ++iter.word;
    }
    index = (iter.word - 1u) * 32u + firstbitlow(iter.remaining);
    iter.remaining &= iter.remaining - 1u;
    if (iter.tree) index = lightOrder[index >> 2u][index & 3u];
    return index < lightCount;
}

#include "dxrlightsample.hlsli"

// The game's deferred spot pass subtracts 1/3 from the squared range term
// and scales by 1.5. Light beyond about 0.65 of the radius contributes nothing.
float RangeAttenuation(LocalLight light, float range)
{
    const float d = range * range;
    return (light.flags & LightFlagSpot) ? max(0.0, 1.5 * d - 0.5) : d;
}

// deferred_lighting PS11/12, with the cone factor equal to one for point fills.
// Share the same lobe between rebuilt surfaces and native HDR shadow removal.
float PointFillAttenuation(float range, float cosine)
{
    range = saturate(range);
    return max(0.0, 1.5 * range * range - 0.5) * saturate((cosine - 0.2) * 1.25);
}

#ifdef DXR_RASTER
float HybridLamp(uint id, float3 pos, float3 face);
#endif

float FillPower(LocalLight light, float range, float cosine)
{
    float fill = PointFillAttenuation(range,cosine);
    if (light.flags & (LightFlagWrappedFill | LightFlagSpot))
    {
        float wrap = saturate(cosine * 0.5 + 0.5);
        fill = RangeAttenuation(light,range) * wrap * wrap * 0.5;
    }
    return fill;
}

float VisibleFill(uint id, LocalLight light, float range, float cosine, float3 pos, float3 n, bool probePass)
{
    float fill = FillPower(light,range,cosine);
    if (!probePass && fill>0.0) LightSample(id,3u);
    [branch] if (fill > 0.0 && (light.flags & LightFlagOccludeFill))
    {
#ifdef DXR_RASTER
        if (!probePass)
        {
            float visibility = HybridLamp(id,pos+n*OriginBias(pos,0.0),n);
            if (visibility >= 0.0)
            {
                ProfileEvent(39u);
                LightSample(id,4u);
                if (visibility <= 0.0) LightSample(id,6u);
                else LightSample(id,7u);
                return fill*visibility;
            }
            ProfileEvent(40u);
        }
#endif
        if (OccludedFill(light,pos,n,probePass,id))
        {
            if (!probePass) LightSample(id,6u);
            return 0.0;
        }
    }
    if (!probePass && fill>0.0) LightSample(id,7u);
    return fill;
}

float DirectAttenuation(LocalLight light, float3 normal, float3 dir, float attenDist)
{
    const float nl = dot(normal, dir);
    if (nl <= 0.0) return 0.0;

    float spot = 1.0;
    if (light.flags & LightFlagSpot)
    {
        const float cosAngle = dot(-dir, light.direction);
        if (cosAngle <= light.outerCos) return 0.0;
        spot = saturate((cosAngle - light.outerCos) / max(light.innerCos - light.outerCos, 1e-4));
        // A projected cutoff needs a well-defined horizontal axis.
        if ((light.flags & LightFlagAsymmetricBeam) && abs(light.direction.z) < 0.7)
        {
            float3 right = normalize(cross(light.direction, float3(0, 0, 1)));
            float3 up = cross(right, light.direction);
            float lx = dot(-dir, right);
            float ly = dot(-dir, up);
            float cutoff = smoothstep(0.14 + max(0.0, lx) * 0.18, -0.02, ly);
            float lobes = 0.72 + 0.28 * (exp(-18.0 * ((lx - 0.12) * (lx - 0.12) + (ly + 0.05) * (ly + 0.05))) +
                                         exp(-18.0 * ((lx + 0.12) * (lx + 0.12) + (ly + 0.05) * (ly + 0.05))));
            spot *= lerp(1.0, cutoff * lobes, 0.75);
        }
    }

    return attenDist * spot * nl;
}

// Project the most important nearby emitter onto a rectangle perpendicular to the
// receiver-to-centre direction. This proposal never substitutes for the actual mesh.
float3 SampleSignBounds(float3 origin, float3 n, float3 diffuseDir, inout uint state, out float diffuseWeight,
    bool needWeight, out float4 guide, float cosineReach)
{
    guide = 0.0;
    diffuseWeight = 1.0;
    int2 cell = int2(floor((origin.xy - gridOrigin.xy) / 24.0));
    if (any(cell < 0) || any(cell >= 16)) return 0.0;
    uint index = cell.y * 16 + cell.x;
    uint mask = signMasks[index >> 2u][index & 3u] & HeightWord(origin.z,8u);
    float best = 0.0;
    uint selected = 0u;
    [loop]
    while (mask != 0u)
    {
        uint j = firstbitlow(mask);
        mask &= mask - 1u;
        float3 delta = signCenters[j].xyz - origin;
        float r = signCenters[j].w;
        float d2 = dot(delta, delta);
        if (d2 < 0.04 || d2 > (16.0 + r) * (16.0 + r)) continue;
        float projected = saturate((dot(delta,n) + r) * rsqrt(d2));
        float score = projected * signExtents[j].w * r*r / (d2 + r*r);
        if (score > best) { best = score; selected = j; }
    }
    if (best <= 0.0005) return 0.0;

    float3 axis = signCenters[selected].xyz - origin;
    float dist = length(axis);
    axis /= dist;
    float3 u = normalize(cross(abs(axis.z) < 0.95 ? float3(0,0,1) : float3(0,1,0), axis));
    float3 v = cross(axis, u);
    float3 extent = signExtents[selected].xyz;
    float2 halfSize = max(0.04, float2(dot(abs(u),extent), dot(abs(v),extent))) / dist;
    float area = 4.0 * halfSize.x * halfSize.y;

    // Balance heuristic for one cosine ray and one uniform rectangle sample.
    // The rectangle's solid angle density is 1 / (area * cos(theta)^3).
    float cosD = dot(diffuseDir, axis);
    if (needWeight && cosD > 0.0 && all(abs(float2(dot(diffuseDir,u), dot(diffuseDir,v))) <= halfSize * cosD))
    {
        float ratio = saturate(dot(diffuseDir,n)) * area * cosD*cosD*cosD / 3.14159265;
        diffuseWeight = ratio / (1.0 + ratio);
    }
    float x = Random(state);
    float y = Random(state);
    float2 uv = (2.0 * float2(x,y) - 1.0) * halfSize;
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = normalize(axis + u * uv.x + v * uv.y);
    ray.TMin = 0.035;
    ray.TMax = 16.0;
    float nl = dot(n,ray.Direction);
    if (nl <= 0.0) return 0.0;
    CountEvent(22);
    float t;
    float3 emitted = TraceLightingEmission(ray,ray.TMax,t,true).rgb;
    if (t < 0.0) return 0.0;
    if (any(emitted > 0.0)) CountEvent(23);
    float c = saturate(dot(ray.Direction,axis));
    float ratio = nl * area * c*c*c / 3.14159265;
    // Secondary hits have no companion cosine ray. Bound their grazing weights.
    guide = float4(ray.Direction,t);
    float weight = any(diffuseDir != 0.0) && t <= cosineReach ? ratio / (1.0 + ratio) : min(1.0, ratio);
    return emitted * weight;
}

// Convert the area density to solid angle for every proposal covering this
// direction, including overlapping triangles. Visibility is evaluated separately.
float NeePdf(uint4 ids, float4 probabilities, float3 origin, float3 dir)
{
    float pdf = 0.0;
    [unroll] for (uint i = 0; i < 4; ++i)
    {
        if (probabilities[i] <= 0.0) continue;
        NeeTriangle tri = neeTriangles[max(1u, ids[i]) - 1u];
        float3 h = cross(dir, tri.v);
        float det = dot(tri.u, h);
        if (abs(det) < 1e-8) continue;
        float3 s = origin - tri.p;
        float3 q = cross(s, tri.u);
        float3 uvt = float3(dot(s,h), dot(dir,q), dot(tri.v,q)) / det;
        bool rect = tri.radius < 0.0;
        float bound = rect ? max(uvt.x,uvt.y) : uvt.x+uvt.y;
        if (all(uvt.xy >= -1e-6) && bound <= 1.000001 && uvt.z > 0.0)
            pdf += probabilities[i] * (rect ? 1.0 : 2.0) * uvt.z * uvt.z / abs(det);
    }
    return pdf;
}

float3 SampleEmitter(float3 origin, float3 n, float3 diffuseDir, inout uint state, out float diffuseWeight,
    bool needWeight, float lampWeight, out float lampScale, out float4 guide, float cosineReach)
{
    guide = 0.0;
    lampScale = 1.0;
    diffuseWeight = 1.0;
    int2 cell = int2(floor((origin.xy - gridOrigin.xy - 64.0) / 8.0));
    uint4 ids = 0;
    if (all(cell >= 0) && all(cell < 32)) ids = SpatialGuides(cell.y * 32 + cell.x,origin.z);
    float4 weights = 0.0;
    [unroll] for (uint i = 0; i < 4; ++i)
    {
        if (!ids[i]) continue;
        NeeTriangle tri = neeTriangles[max(1u, ids[i]) - 1u];
        bool rect = tri.radius < 0.0;
        float3 d = tri.p - origin + (tri.u + tri.v) * (rect ? 0.5 : 1.0/3.0);
        float d2 = dot(d,d);
        float reach = 16.0 + abs(tri.radius);
        if (d2 < 0.0001 || d2 > reach * reach) continue;
        float projected = (rect ? 1.0 : 0.5) * abs(dot(cross(tri.u,tri.v), d)) * rsqrt(d2);
        float facing = saturate((dot(n,d) + abs(tri.radius)) * rsqrt(d2));
        weights[i] = tri.gain * projected * facing / (d2 + tri.area);
    }
    float total = dot(weights, float4(1,1,1,1));
    if (total <= 1e-6) return SampleSignBounds(origin,n,diffuseDir,state,diffuseWeight,needWeight,guide,cosineReach);

    // Combine the triangle proposals and the resampled local-light tail before
    // tracing visibility. Keep both reciprocal selection probabilities bounded.
    float emitterScale = 1.0;
    if (lampWeight > 0.0)
    {
        float probability = clamp(total/(total+lampWeight),0.125,0.875);
        if (Random(state) >= probability)
        {
            lampScale = rcp(1.0-probability);
            return 0.0;
        }
        lampScale = 0.0;
        emitterScale = rcp(probability);
    }
    weights /= total;
    float pick = Random(state);
    uint selected = 0;
    [unroll] for (uint j = 0; j < 4; ++j)
    {
        if (weights[j] > 0.0 && pick >= 0.0) selected = j;
        pick -= weights[j];
    }
    NeeTriangle target = neeTriangles[max(1u, ids[selected]) - 1u];
    float x = Random(state);
    float y = Random(state);
    float3 delta = target.p - origin + (target.radius < 0.0 ?
        x*target.u+y*target.v : sqrt(x)*lerp(target.u,target.v,y));
    bool companion = any(diffuseDir != 0.0);
    // The guided estimator still has a companion on misses. Only the
    // reciprocal weight for the diffuse contribution can be skipped.
    [branch] if (companion && needWeight)
    {
        float cosine = saturate(dot(n,diffuseDir)) / 3.14159265;
        diffuseWeight = cosine / max(1e-8, cosine + NeePdf(ids, weights, origin, diffuseDir));
    }

    if (dot(n,delta) <= 0.0) return 0.0;
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = normalize(delta);
    ray.TMin = 0.035;
    ray.TMax = 16.0;
    CountEvent(20);
    float t;
    float3 emitted = TraceLightingEmission(ray,ray.TMax,t,true).rgb;
    if (t < 0.0 || !any(emitted > 0.0)) return 0.0;
    CountEvent(21);
    float density = NeePdf(ids, weights, origin, ray.Direction);
    if (density <= 0.0) return 0.0;
    float cosine = saturate(dot(n,ray.Direction)) / 3.14159265;
    guide = float4(ray.Direction,t);
    return emitted * (emitterScale*min(1.0, cosine / (density + (companion && t <= cosineReach ? cosine : 0.0))));
}

float3 SampleSign(float3 origin, float3 n, float3 diffuseDir, inout uint state, out float diffuseWeight, bool needWeight = true)
{
    float unused;
    float4 guide;
    return SampleEmitter(origin,n,diffuseDir,state,diffuseWeight,needWeight,0.0,unused,guide,16.0);
}

// Pick a point on each bounded editor light. Axis is the outward normal of
// the panel or the long axis of the tube. Width and height are half extents.
float3 EditedLight(float3 pos, float3 n, inout uint seed)
{
    float3 result = 0.0;
    [loop] for (uint j = 0; j < areaCount; ++j)
    {
        AreaEmitter source = areaLights[j];
        float3 d = source.center - pos;
        if (source.shape < 0.5 || dot(d,d) >= source.reach * source.reach) continue;
        float3 u = normalize(cross(source.axis,abs(source.axis.z) < 0.95 ? float3(0,0,1) : float3(0,1,0)));
        float3 v = cross(source.axis,u);
        float a = Random(seed);
        float b = Random(seed);
        float3 outward = source.axis;
        if (source.shape < 1.5)
            d += (2.0*a-1.0)*source.width*u + (2.0*b-1.0)*source.height*v;
        else
        {
            float angle = a * 6.2831853;
            if (source.shape < 2.5)
                d += sqrt(b)*(source.width*cos(angle)*u + source.height*sin(angle)*v);
            else
            {
                outward = cos(angle)*u + sin(angle)*v;
                d += outward*source.width + source.axis*(2.0*b-1.0)*source.height;
            }
        }
        float dist = length(d);
        if (dist < 0.09 || dist >= source.reach) continue;
        float3 dir = d / dist;
        float power = saturate(dot(n,dir))*saturate(dot(outward,-dir));
        if (power <= 0.0 || TraceShadowAny(pos,dir,dist-0.04)) continue;
        float fade = 1.0 - dist*dist/(source.reach*source.reach);
        result += source.color * (power * fade * fade / (1.0 + dist*dist));
    }
    return result;
}

// Match deferred_lighting and local_light_specular_ggx.patch. A hidden hit
// has no G-buffer, so infer its gloss and specular mask from the DXR material.
float PaintSunHighlight(float3 n, float3 view, float roughness, float specular)
{
    const float alpha = max(roughness * roughness, 0.004);
    const float exponent = clamp(0.5 / (alpha * alpha) - 0.5, 1.0, 512.0);
    const float mask = saturate((specular - 0.015) / 0.135);
    const float scale = mask * paintSpecularScale;
    if (paintSunGGX <= 0.0)
        return scale * pow(saturate(dot(reflect(-view,n), sunDirection)), exponent);

    const float3 h = normalize(view + sunDirection);
    const float nl = saturate(dot(n,sunDirection));
    const float nv = saturate(dot(n,view));
    const float nh = saturate(dot(n,h));
    const float3 axis = sunDirection + float3(0.001,0.0013,0.0007);
    const float3 tangent = axis - n * dot(axis,n);
    const float3 x = tangent * rsqrt(max(dot(tangent,tangent), 1e-12));
    const float2 slope = float2(dot(h,x), dot(h,cross(n,x)));
    const float2 a2 = min(1.0, float2(paintLobe.z,1.0) * (2.0 / (4.0 * exponent + 2.0)));
    const float q = nh * nh + dot(slope * slope, rcp(a2));
    const float a = sqrt(a2.x * a2.y);
    const float distribution = rcp(max(1e-8, q * q * a));
    const float visibility = rcp(lerp(2.0 * nl * nv, nl + nv, sqrt(a)) + 0.0001);
    const float fresnel = lerp(0.125, 1.0, saturate(paintLobe.y * pow(1.0 - saturate(dot(sunDirection,h)), 5.0)));
    return scale * paintSunGGX * min(paintLobe.w, distribution * visibility * nl * fresnel * paintLobe.x);
}

RWTexture2D<float4> probeAtlas : register(u16);
RWTexture2D<float4> nextProbeAtlas : register(u34);

// Six directional radiance/depth lobes, two packed second-moment texels and a tag.
float ProbeSpacing(uint level) { return level == 3u ? 0.5 : float(1u << (2u*level)); }
uint ProbeLevel(float3 p)
{
    if (!(giMode & RasterIndependent)) return 1u;
    float3 a = abs(p-EyePosition());
    float extent = max(max(a.x,a.y),2.5*a.z);
    return extent < 2.5 ? 3u : (extent < 5.0 ? 0u : (extent < 20.0 ? 1u : 2u));
}
int3 ProbeBase(uint level) { return int3(floor(EyePosition()/ProbeSpacing(level))) - int3(8,8,4); }
uint2 ProbeAddress(int3 cell, uint level)
{
    const uint3 p = uint3(cell) & uint3(15,15,7);
    return uint2(p.x*9u, p.y + p.z*16u + level*128u);
}

float4 ProbeTag(int3 cell, uint level)
{
    int2 tile = int2(floor((float2(cell.xy)*ProbeSpacing(level)-gridOrigin.xy)/24.0));
    uint i = uint(clamp(tile.y,0,15)*16 + clamp(tile.x,0,15));
    uint salt = probeGeometry[i>>2u][i&3u];
    // All four integers are exactly representable even far from the origin.
    uint key = Hash(salt ^ Hash(asuint(cell.x)) ^ Hash(asuint(cell.y)*31u) ^ asuint(cell.z));
    return float4(float3(uint3(cell)&2047u),float(key&2047u));
}

float ProbeVisibility(uint2 base, uint face, float d, float spacing)
{
    float mean = probeAtlas[base+uint2(face,0)].w;
    float m2 = probeAtlas[base+uint2(7u+(face-1u)/3u,0)][(face-1u)%3u];
    float variance = max(0.01,m2-mean*mean);
    float excess = max(0.0,d-mean-min(0.35,0.12*spacing));
    float p = variance/(variance+excess*excess);
    return p*p*p;
}

// Match the terminal probe contribution on full and cached receivers.
static const float ProbeBounceWeight = 0.22;

// Read the last completed world grid. Never sample the atlas being updated.
// The tag rejects wrapped cells and the stored distance rejects walls.
float3 CachedBounce(float3 pos, float3 n)
{
    if (!probeHistory || (qualityFlags & 1u)) return 0.0;
    uint level = ProbeLevel(pos);
    float spacing = ProbeSpacing(level);
    int3 cell = int3(round((pos + n * min(0.35,0.35*spacing)) / spacing));
    uint2 base = ProbeAddress(cell,level);
    if (any(probeAtlas[base] != ProbeTag(cell,level))) return 0.0;
    float3 delta = float3(cell) * spacing - pos;
    float d = max(length(delta),0.01);
    float3 a = abs(delta);
    uint face = a.x > max(a.y,a.z) ? (delta.x > 0 ? 2u : 1u) :
        (a.y > a.z ? (delta.y > 0 ? 4u : 3u) : (delta.z > 0 ? 6u : 5u));
    float visibility = ProbeVisibility(base,face,d,spacing) * saturate(0.65 + dot(n,delta) / d);
    if (visibility <= 0.0) return 0.0;
    float3 w = n*n;
    return visibility * (w.x * probeAtlas[base + uint2(n.x < 0 ? 2 : 1,0)].rgb +
        w.y * probeAtlas[base + uint2(n.y < 0 ? 4 : 3,0)].rgb +
        w.z * probeAtlas[base + uint2(n.z < 0 ? 6 : 5,0)].rgb);
}

float3 ProbeLight(float3 position, float3 normal, bool tetra);

float3 SurfaceSkySpecular(float3 normal, float3 viewDir, float hitRoughness, float3 f0)
{
    // Sky IBL for off-screen materials. Limit sky energy by local ambient
    // lighting so an interior cannot acquire an outdoor specular floor.
    const float3 reflected = reflect(-viewDir, normal);
    const float rough = saturate(hitRoughness);
    const float skyWeight = saturate(lerp(reflected.z, normal.z, rough * rough));
    const float3 sky = lerp(skyHorizonColor, skyZenithColor, skyWeight);
    const float3 ambient = max(0.0, ambientColor * ambientScale);
    const float3 environment = lerp(ambient, min(sky, 2.0 * ambient), skyWeight * (1.0 - interiorFactor * 0.9));
    const float grazing = pow(1.0 - saturate(dot(normal, viewDir)), 5.0);
    const float3 fresnel = f0 + (1.0 - f0) * grazing * (1.0 - rough);
    return environment * fresnel * (1.0 - 0.75 * rough);
}

// Transmittance of sunlight through the 3D volumetric cloud layer at worldPos.
float CloudShadowAt(float3 worldPos)
{
    if (!(giMode & RasterClouds) || interiorFactor > 0.5 || sunDirection.z < 0.05) return 1.0;
    float rawCover = max(gridOrigin.z, surfaceWetness.w * 0.88);
    if (rawCover <= 0.16) return 1.0;
    float cover = clamp(rawCover, 0.16, 0.95);
    float t = max(0.0, (1050.0 - worldPos.z) / max(sunDirection.z, 0.12));
    float3 p = worldPos + sunDirection * min(t, 12000.0);
    float3 uvw = float3(p.xy * 0.00026 + float2(0.011, 0.006) * waterTime, 0.35);
    float4 s = cloudBaseVol.SampleLevel(linearSampler, uvw, 0.0);
    float shape = s.r * 0.625 + s.g * 0.25 + s.b * 0.125;
    float d = saturate((shape - (1.0 - cover)) / max(cover, 0.05));
    float strength = smoothstep(0.16, 0.42, rawCover);
    return lerp(1.0, 0.35, smoothstep(0.05, 0.75, d * d) * strength);
}

uint CurrentLightIndex(uint oldIndex);
#ifdef DXR_RASTER
// Per-invocation data. The caller validates reprojection before loading either record.
static uint4 gLampHistory = 0u; // centre sample, previous pixel XY, one-based current index
uint4 LampCandidates();
static uint gSunBlocker = 0u;
static uint gLampBlocker = 0u;
static uint gSelectedLamp = 0u;
#endif
// Thread-local deferred sun shadow handoff for NRD SIGMA.
static float gDeferredSunHitDist = 65504.0;
#ifdef DXR_QUEUE_SUN
static bool gQueueSun = false;
static float3 gSunOrigin = 0.0, gSunDirection = 0.0;
static float gSunMinT = 0.0;
#endif
static float3 gDeferredSunLight = 0.0;
static float3 gCameraDirect = 0.0;
// The randomly sampled local lights share the diffuse denoiser. Keep
// deterministic lights, emission and sharp highlights in the direct pass.
static float3 gSampledLocal = 0.0;

bool OccludesSpan(uint key, float3 origin, float3 dir, float limit,
    bool checkEnd, float3 endOrigin, out bool coversSpan, out float distanceHit);

bool SunBlocked(float3 origin, float3 dir, float limit, float minT)
{
#ifdef DXR_RASTER
    if (giMode & RasterDirectHistory)
    {
        if (OccludesSegment(gSunBlocker,origin,dir,limit)) return true;
        bool building;
        return QueryBlocker(origin,dir,limit,building,gSunBlocker,minT);
    }
#endif
    return SecondaryShadow(origin,dir,limit,0u,false,minT);
}

// 1-ray distance-to-occluder query for NRD SIGMA_SHADOW (handles opaque + cutout alpha).
float TraceSunOccluderDist(float3 origin, float3 dir, float maxDist, float minT)
{
    // SIGMA needs the nearest blocker. A verified face bounds traversal,
    // leaving nearer dynamic objects and alpha cutouts in the query.
    float upper = 65504.0;
#ifdef DXR_RASTER
    bool unused;
    float bound;
    if (OccludesSpan(gSunBlocker,origin,dir,maxDist,false,origin,unused,bound))
        upper = bound;
#endif
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = dir;
    ray.TMin = minT;
    ray.TMax = min(maxDist,upper);
    RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> query;
    query.TraceRayInline(shadowScene, RAY_FLAG_NONE, WorldMask, ray);
    while (query.Proceed())
    {
        if (query.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE &&
            AcceptCandidateAlpha(query.CandidateInstanceID(), query.CandidatePrimitiveIndex(), query.CandidateTriangleBarycentrics(), query.WorldRayDirection(),query.CandidateTriangleRayT()))
            query.CommitNonOpaqueTriangleHit();
    }
    if (query.CommittedStatus() != COMMITTED_TRIANGLE_HIT) return upper;
#ifdef DXR_RASTER
    uint id = query.CommittedInstanceID();
    TrackBlocker(id,query.CommittedPrimitiveIndex(),query.CommittedTriangleBarycentrics(),true);
    if (instanceMeta.Load(id*MetaStride+MetaBlockerInfo)>>1u)
        gSunBlocker = 1u+4u*id+(query.CommittedPrimitiveIndex()&3u);
#endif
    return query.CommittedRayT();
}

// Physically-based soft RT sun visibility with contact-hardening penumbra.
// Uses a 2-tap opposite early-out so ~88% of pixels (fully lit/occluded) trace 2 rays
// and only penumbra edges trace all 4 rotated Vogel-disk samples.
// Clear disc half-angle. The wider overcast lobe approximates diffuse cloud light.
float SunTangent() { return lerp(0.00465,0.036,saturate(gridOrigin.z)); }

// The host supplies falloff range separately. Do not treat it as emitter size.
float LampRadius(LocalLight light)
{
    if (light.flags & LightFlagWindow)
        return clamp(sqrt(abs(light.halfSpacing*light.pad.x)),0.12,1.5);
    if (light.flags & LightFlagVehicle) return 0.085;
    return ((light.flags & LightFlagSpot) || light.outerCos > 0.0) ? 0.14 : 0.22;
}

float SunShadowVisibility(float3 origin, float3 sunDir, float maxDist, bool primary, bool probePass, float minT = 0.04)
{
    if (!primary || probePass)
        return SecondaryShadow(origin, sunDir, maxDist, 0u, probePass, minT) ? 0.0 : 1.0;
    float3 up = abs(sunDir.z) < 0.99 ? float3(0, 0, 1) : float3(1, 0, 0);
    float3 t = normalize(cross(up, sunDir));
    float3 b = cross(sunDir, t);
    float radius = SunTangent();
    // Per-pixel Interleaved Gradient Noise (eliminates world-space grid squares in sun penumbras).
    float4 cl = mul(worldToClip, float4(origin - EyePosition(), 0.0));
    float2 sp = (cl.xy / max(abs(cl.w), 1e-4) * float2(0.5, -0.5) + 0.5) * float2(renderSize);
    float ign = frac(52.9829189 * frac(dot(floor(sp), float2(0.06711056, 0.00583715))));
    float angle = frac(ign + float(frame & 63u) * 0.61803398875) * 6.2831853;
    float s0, c0;
    sincos(angle, s0, c0);
    // Keep one inline query in the shader. Test the opposite pair first,
    // preserving the blocker hint and the original penumbra tap order.
    float visible = 0.0;
    [loop] for (uint tap = 0u; tap < 4u; ++tap)
    {
        float3 axis = tap < 2u ? t*c0+b*s0 : -t*s0+b*c0;
        float offset = tap < 2u ? (tap == 0u ? 0.72 : -0.72) : (tap == 2u ? 0.42 : -0.95);
        float3 direction = normalize(sunDir+axis*(radius*offset));
        visible += SunBlocked(origin,direction,maxDist,minT) ? 0.0 : 1.0;
        if (tap == 1u && visible != 1.0) return 0.5*visible;
    }
    return 0.25*visible;
}

// All sampled local lights use the same material response, regardless of
// their rank or whether they came from temporal reuse.
void ShadeLocalMaterial(HitInfo hit, float3 pos, float3 view, float3 l, float3 rad,
    float3 f0, float roughness, inout float3 diffuse, inout float3 highlight)
{
    float3 n = hit.worldNormal;
    rad *= TerminatorWeight(hit,l);
    float3 base = hit.albedo*rad;
    [branch] if (hit.family & 2048u)
    {
        float transmission = CoatTransmission(hit,n,view,l);
        diffuse += base*transmission;
        highlight += rad*(transmission*(GgxHighlight(n,view,l,f0,roughness)+
            MicroGlint(pos,n,view,l,hit.family,hit.flakes))+ClearcoatLobe(hit,view,l));
        return;
    }
    diffuse += base;
    [branch] if (hit.foliage)
    {
        diffuse += base*float3(1.08,1.14,0.82)*(0.22*pow(saturate(dot(-view,l)),2.5));
        highlight += rad*GgxHighlight(n,view,l,f0,max(0.62,roughness));
        return;
    }
    if (hit.family & 1u) diffuse += SkinSubsurface(n,view,l,rad,hit.albedo);
    if (hit.family & 1048576u)
    {
        float sheen = pow(1.0-saturate(dot(n,view)),4.0);
        highlight += base*(0.12*sheen);
        return;
    }
    highlight += rad*GgxHighlight(n,view,l,f0,roughness);
    if (hit.family & 8388608u) highlight += rad*MicroGlint(pos,n,view,l,hit.family,hit.flakes);
}

// Keep the endpoint gap proportional for close lights. A fixed gap can
// discard the entire shadow segment between nearby surfaces.
float ShadowReach(float distanceToSource, float gap)
{
    return distanceToSource-min(gap,0.12*distanceToSource);
}

float3 LightTransmission(float3 origin, float3 direction, float minT, float limit)
{
    RayDesc segment;
    segment.Origin = origin;
    segment.Direction = direction;
    segment.TMin = minT;
    segment.TMax = limit;
    return PaneTransmission(segment,limit,(giMode & RasterIndependent) ? (8u | StorefrontMask) : 8u);
}

#ifdef DXR_RASTER
#include "dxrhybrid.hlsli"
#endif

struct LightEvalOptions
{
    bool primary;
    bool reflection;
    bool storefront;
    bool probePass;
    bool directOnly;
    bool diffuseBounce;
    float ambientWeight;
    float emitterWeight;
    uint pixelIndex;
};

LightEvalOptions SurfaceLightOptions(bool reflection = false, bool storefront = false)
{
    LightEvalOptions o = (LightEvalOptions)0;
    o.reflection = reflection;
    o.storefront = storefront;
    o.ambientWeight = 1.0;
    o.emitterWeight = 1.0;
    return o;
}

LightEvalOptions PrimaryLightOptions(uint pixelIndex, bool directOnly = false, float ambient = 1.0)
{
    LightEvalOptions o = SurfaceLightOptions();
    o.primary = true;
    o.pixelIndex = pixelIndex;
    o.directOnly = directOnly;
    o.ambientWeight = ambient;
    o.emitterWeight = ambient;
    return o;
}

float3 RebuiltLight(HitInfo hit, float3 worldPos, float3 viewDir, LightEvalOptions options)
{
    const bool primary = options.primary;
    const bool reflection = options.reflection;
    const bool storefront = options.storefront;
    const bool probePass = options.probePass;
    const bool directOnly = options.directOnly;
    const bool diffuseBounce = options.diffuseBounce;
    const float ambientWeight = options.ambientWeight;
    const float emitterWeight = options.emitterWeight;
    const float3 normal = hit.worldNormal;
    const float3 albedo = hit.albedo;
    const float3 f0 = lerp(hit.specular.xxx, saturate(albedo), hit.metallic);
    const float hitRoughness = hit.roughness;
    // Centimetre-scale world biases skip noses, brows and hair cards.
    const bool fine = primary && (giMode & RasterIndependent) && (hit.family & (1u | 16384u));
    const float shadowOffset = OriginBias(worldPos,hit.t);
    const float shadowMin = shadowOffset*0.5;
    const float3 lift = RayFace(hit)*shadowOffset;

    // Ambient hemisphere from the environment inputs
    const float hemiDown = saturate(-normal.z * 0.5 + 0.5);
    float3 diffuse = albedo * ambientColor * lerp(1.0, 0.85, hemiDown) * ambientScale;
    float3 highlight = 0.0;
    const bool nativePaint = !(giMode & RasterIndependent) && (reflection || primary) && (hit.family & 2048u) && !hit.customPbr && paintCurve.z > 0.0;
    float3 separateLight = 0.0;
    if (nativePaint)
    {
        separateLight = albedo * max(0.0, paintAmbient + hemiDown * paintHemisphere);
        diffuse = 0.0;
    }

    // A continuation ray supplies the hemisphere at non-terminal path vertices.
    float environmentWeight = directOnly ? 0.0 : ambientWeight;
    diffuse *= environmentWeight;
    separateLight *= environmentWeight;

    // Feed a bounded diffuse fraction back into the next generation.
    // The local albedo transfers hue. Metallic and specular energy stay out.
    if (!directOnly && probeHistory && !(qualityFlags & 1u) && hit.t < 36.0)
    {
        float3 bounce;
        if ((primary || reflection) && hit.t < 10.0 && budgetPressure < 0.5)
        {
            bool tetra = false;
#ifdef DXR_RASTER
            tetra = (hybridInfo.x & HybridGI) && primary && hit.staticBuilding && !hit.dynamic && !hit.foliage &&
                !hit.ticker && !hit.emissionChanged &&
                !hit.customPbr && !hit.vehicleOwner && !hit.coatCode && !hit.flakes &&
                !(hit.family & (1u|2048u|4096u|16384u)) && hit.roughness >= 0.449 &&
                hit.specular <= 0.06 && hit.metallic <= 0.01 && (hit.dry || wetness <= 0.05);
            if (tetra) ProfileEvent(46u);
            else ProfileEvent(47u);
#endif
            bounce = ProbeLight(worldPos,normal,tetra);
        }
        else
            bounce = CachedBounce(worldPos,normal);
        diffuse += ProbeBounceWeight * (1.0-hit.metallic) * saturate(albedo) * bounce;
    }

    // Sun / moon directional light matching deferred_lighting (albedo * c18.xyz * c18.w * nl, no / PI)
    gDeferredSunHitDist = 0.0;
    gDeferredSunLight = 0.0;
    if (sunIntensity > 0.0)
    {
        const float nl = dot(normal, sunDirection);
        float3 sunOrigin = worldPos + lift;
        bool nrdSigmaSun = primary && !probePass && !reflection && ((giMode & RasterNrd) != 0u);
        float sunVis = 0.0;
        // Keep the skin wrap on the same side of the surface as the
        // diffuse lobe. A second test behind the face leaves a hard seam.
        if (nl > 0.0 || (fine && (hit.family & 1u) && nl > -0.35))
        {
#if defined(DXR_RASTER) && !defined(DXR_PT_PRIMARY)
            // Keep camera and specular visibility ray traced in interactive PT.
            float mappedSun = -1.0;
            [branch] if (!probePass && (parity == 21u || (!primary && diffuseBounce)))
                mappedSun = HybridSun(sunOrigin,RayFace(hit),min(maxRayDistance,120.0),primary);
            if (nrdSigmaSun && mappedSun > 0.001 && mappedSun < 0.999)
            {
                SamplingEvent(15u);
                mappedSun = -1.0;
            }
            if (primary)
            {
                if (mappedSun >= 0.0) ProfileEvent(36u);
                else ProfileEvent(37u);
            }
            [branch] if (mappedSun >= 0.0)
            {
                // PCSS is already filtered. Keep it in direct colour so SIGMA
                // cannot apply a second shadow to this receiver.
                nrdSigmaSun = false;
                gDeferredSunHitDist = 65504.0;
                sunVis = mappedSun;
                if (primary && hit.t < 14.0 && mappedSun > 0.0)
                {
                    bool building;
                    ProfileEvent(64u);
                    if (QueryBlocker(sunOrigin,sunDirection,min(maxRayDistance,0.65),building,gSunBlocker,shadowMin))
                    {
                        ProfileEvent(65u);
                        sunVis = 0.0;
                    }
                }
            }
            else
#elif defined(DXR_PT_PRIMARY)
            if (primary) ProfileEvent(37u);
#endif
            if (nrdSigmaSun)
            {
#ifdef DXR_RASTER
                ProfileEvent(66u);
#endif
                float radius = SunTangent();
                float3 up = abs(sunDirection.z) < 0.99 ? float3(0, 0, 1) : float3(1, 0, 0);
                float3 tAxis = normalize(cross(up, sunDirection));
                float3 bAxis = cross(sunDirection, tAxis);
                // Keep the sampling sequence attached to the receiver pixel.
                // The normal offset of the shadow ray can cross a pixel boundary.
                float2 disk = DiffuseSample(options.pixelIndex^0x431d25a9u);
                float ang = disk.x * 6.2831853;
                float rDisk = sqrt(disk.y) * radius;
                float s0, c0;
                sincos(ang, s0, c0);
                float3 jitterDir = normalize(sunDirection + (tAxis * c0 + bAxis * s0) * rDisk);
#ifdef DXR_QUEUE_SUN
                gQueueSun = true;
                gSunOrigin = sunOrigin;
                gSunDirection = jitterDir;
                gSunMinT = shadowMin;
#else
                gDeferredSunHitDist = TraceSunOccluderDist(sunOrigin, jitterDir, min(maxRayDistance, 120.0), shadowMin);
#endif
                sunVis = 1.0; // NRD SIGMA_SHADOW applies denoised shadow in ResolveNrd
            }
            else
                sunVis = SunShadowVisibility(sunOrigin, sunDirection, min(maxRayDistance, 120.0), primary && hit.t < 90.0, probePass, shadowMin);
        }
        if (sunVis > 0.0)
        {
            float3 sunLight = sunColor * sunIntensity * sunVis * CloudShadowAt(worldPos) * TerminatorWeight(hit,sunDirection);
#ifndef DXR_COMPACT_TRACE
            // Independent receivers can sit behind either type of sheet.
            // Limit the sun query to nearby panes around the receiver.
            bool localPanes = (giMode & RasterIndependent) && !probePass && hit.t < 24.0;
            if (!(qualityFlags & 2u) && (localPanes ||
                (!diffuseBounce && hit.vehicleOwner && !nativePaint && (reflection || primary) && hit.t < 24.0)))
                sunLight *= LightTransmission(sunOrigin,sunDirection,shadowMin,min(8.0,maxRayDistance));
#endif
            // The game adds the sun after the shadow test, outside the
            // generic local-light rolloff and metallic diffuse attenuation.
            if (nativePaint)
            {
                float3 base = albedo*saturate(nl*paintCurve.x+paintCurve.y) +
                    PaintSunHighlight(normal,viewDir,hitRoughness,hit.specular) +
                    MicroGlint(worldPos,normal,viewDir,sunDirection,hit.family,hit.flakes);
                float3 pSun = sunLight * (base*CoatTransmission(hit,normal,viewDir,sunDirection) +
                    ClearcoatLobe(hit,viewDir,sunDirection));
                if (nrdSigmaSun) gDeferredSunLight = pSun;
                else separateLight += pSun;
            }
            else
            {
                float baseEnergy = CoatTransmission(hit,normal,viewDir,sunDirection);
                float3 sDiff = albedo * sunLight * (max(nl,0.0)*baseEnergy);
                if (hit.family & 1u)
                    sDiff += SkinSubsurface(normal, viewDir, sunDirection, sunLight, albedo);
                float3 sSpec = sunLight * (baseEnergy*(GgxHighlight(normal,viewDir,sunDirection,f0,hitRoughness) +
                    MicroGlint(worldPos,normal,viewDir,sunDirection,hit.family,hit.flakes)) +
                    ClearcoatLobe(hit,viewDir,sunDirection));
                // Primary camera sunlight is composed outside the lamp
                // rolloff with either inline or deferred visibility.
                float3 solar = sDiff * (1.0 - f0) * (1.0 - hit.metallic) + sSpec;
#ifdef DXR_RASTER
                if (primary)
                {
                    uint channel = splitOptions.x >> 8u;
                    if (channel == CameraSunDiffuse) gCameraDirect = sDiff * (1.0-f0) * (1.0-hit.metallic);
                    if (channel == CameraSunSpecular) gCameraDirect = sSpec;
                }
#endif
                if (nrdSigmaSun) gDeferredSunLight = solar;
                else if (primary && (giMode & RasterIndependent)) separateLight += solar;
                else
                {
                    diffuse += sDiff;
                    highlight += sSpec;
                }
            }
        }
        else
        {
            bool skin = !fine && (hit.family & 1u) && nl <= 0.0 && nl > -0.35;
            [branch] if (skin || (hit.foliage && nl < 0.0))
            {
                if (!SecondaryShadow(worldPos-normal*0.04,sunDirection,min(maxRayDistance,120.0),0u,probePass))
                {
                    if (skin)
                        diffuse += SkinSubsurface(normal,viewDir,sunDirection,sunColor*sunIntensity,albedo);
                    else
                    {
                        // Thin cutout leaves transmit tinted backlight with view-dependent forward scattering.
                        float fwd = pow(saturate(dot(-viewDir,sunDirection)),3.0);
                        float3 leafTint = sqrt(saturate(albedo))*albedo;
                        float thickness = rcp(max(0.18,-nl));
                        float3 transmission = leafTint*exp(-thickness*float3(0.38,0.19,0.48));
                        diffuse += transmission*sunColor*sunIntensity*CloudShadowAt(worldPos)*((-nl)*0.45+fwd*0.55);
                    }
                }
            }
        }
    }

#ifndef DXR_COMPACT_TRACE
#ifdef DXR_RASTER
    // Remove the hemisphere, probes and any sun transmission already
    // present before the local and emissive light loops.
    if (primary && (splitOptions.x >> 8u) == CameraLocal)
        gCameraDirect = -diffuse * (1.0-f0) * (1.0-hit.metallic);
#endif
    // Reserve two exact lights when spatiotemporal resampling is available,
    // four otherwise. Stream displaced ranks into the same fresh reservoir.
    uint4 best = 0xffffffffu;
    float4 bestScore = 0.0;
    float4 bestAtten = 0.0;
    uint state = (primary && !directOnly) ? 0x9e3779b9u :
        primary ? Hash(asuint(floor(worldPos.x * 8.0)) ^ Hash(asuint(floor(worldPos.y * 8.0))) ^ asuint(floor(worldPos.z * 8.0))) :
        Hash(asuint(worldPos.x) ^ Hash(asuint(worldPos.y) ^ Hash(asuint(worldPos.z) ^ (frame * 0x9e3779b9u))));
#ifdef DXR_RASTER
    bool reference = (hybridInfo.x & ReferenceFrame) != 0u;
    bool sampled = !probePass && !storefront && !reflection &&
        (primary ? (hybridInfo.x & SampleDirect) && (giMode & RasterNrd) && !hit.dynamic &&
            !hit.foliage && !hit.vehicleOwner && !hit.coatCode && hitRoughness >= 0.45 && hit.metallic < 0.1 :
            (hybridInfo.x & SampleSecondary) != 0u);
    if (sampled)
    {
        if (primary) SamplingEvent(0u);
        else SamplingEvent(1u);
    }
#else
    const bool reference = false, sampled = false;
#endif
    bool reuseDirect = !sampled && !reference && (giMode & RasterDirectHistory) && primary;
    // Reflections keep the dominant lamp and draw one visibility-tested
    // proposal from the remaining ranks. Reference can test every lamp.
#ifdef DXR_RASTER
    bool reflectedPt = reflection && !storefront && !probePass && (giMode & RasterIndependent) && parity == 22u;
    if (reflectedPt && (hybridInfo.x & ExactReflectionLights)) reference = true;
#else
    const bool reflectedPt = false;
#endif
    // Dynamic receivers do not read lamp history. Keep their stable ranks.
    uint lastRank = reuseDirect && (giMode & RasterHistoryValid) && !hit.dynamic && hitRoughness >= 0.35 ? 1u : 3u;
    if (reflectedPt) lastRank = 0u;
    if (reuseDirect || sampled || reference)
        state = Hash(state ^ frame ^ asuint(worldPos.x) ^ Hash(asuint(worldPos.y)));
    // A vertical set of receivers can share the same x,y coordinates.
    if (sampled || reference) state = Hash(state ^ asuint(worldPos.z) ^ 0x377c92bdu);
    float reservoirTotal = 0.0;
    float chosenScore = 0.0;
    float chosenAtten = 0.0;
    uint chosen = 0xffffffffu;
#endif

#ifdef DXR_DIRECT_TRACE
    LightIterator iter = BeginLights(worldPos);
#else
    LightIterator iter = BeginLights(worldPos);
    if (!probePass) iter = BeginSurfaceLights(worldPos);
#endif
    uint i;
#ifdef DXR_COMPACT_TRACE
    [loop] while (NextLight(iter,i))
#else
    LightDraws draws = BeginDraws(iter,normal,sampled,primary,state);
    float correction;
    [loop] while (NextDraw(iter,draws,i,correction))
#endif
    {
        const LocalLight light = lights[i];
#ifdef DXR_RASTER
        if (!probePass) LightSample(i,primary ? 0u : 1u);
        if (primary) ProfileEvent(32u);
        else if (!probePass) ProfileEvent(44u);
#endif
        const float3 toLight = light.position - worldPos;
#ifndef DXR_COMPACT_TRACE
        // A paired spot is one submitted power split over two apertures.
        if (primary && light.halfSpacing > 0.0 && (light.flags & LightFlagSpot))
        {
            float2 side = float2(-light.direction.y,light.direction.x);
            side *= light.halfSpacing*rsqrt(max(1e-6,dot(side,side)));
            [loop] for (int aperture=0;aperture<2;++aperture)
            {
                float3 d = toLight+float3(aperture ? side : -side,0.0);
                float d2 = dot(d,d);
                float fall = 1.0-d2*light.inverseRadius*light.inverseRadius;
                if (d2 <= 0.04 || fall <= 0.0) continue;
                LightSample(i,2u);
                float3 l = d*rsqrt(d2);
                float power = DirectAttenuation(light,normal,l,RangeAttenuation(light,fall));
                if (power <= 0.0) continue;
                LightSample(i,3u);
                float3 fromSurface = d-lift;
                float reach = length(fromSurface);
                if (SecondaryShadow(worldPos+lift,fromSurface/max(reach,1e-5),
                    ShadowReach(reach,0.14),1u,false,shadowMin,i,97u)) { LightSample(i,6u); continue; }
                LightSample(i,7u);
                float3 rad = 0.5*power*light.color;
                ShadeLocalMaterial(hit,worldPos,viewDir,l,rad,f0,hitRoughness,diffuse,highlight);
            }
            continue;
        }
#endif
        const float distSq = dot(toLight, toLight);
        const float x = distSq * light.inverseRadius * light.inverseRadius;
        if (x >= 1.0 || distSq <= 0.04) continue;

        // PointFillAttenuation reaches zero well before the physical
        // radius. Wrapped fills and spots have a different falloff.
        if ((light.flags & (LightFlagFill | LightFlagWrappedFill | LightFlagSpot)) == LightFlagFill &&
            x >= 0.42265)
        {
#ifdef DXR_RASTER
            if (primary) ProfileEvent(38u);
#endif
            continue;
        }
        if (!probePass) LightSample(i,2u);
        const float invDist = rsqrt(distSq);
        const float3 dir = toLight * invDist;
        const float falloff = 1.0 - x;
        if (light.flags & LightFlagFill)
        {
#ifdef DXR_RASTER
            if (primary && (hybridInfo.x & HybridCensus))
            {
                FrameEvent(34u);
                if (light.flags & LightFlagWindow) FrameEvent(101u);
                if (light.flags & LightFlagOccludeFill) FrameEvent(72u);
                if (light.flags & LightFlagWrappedFill) FrameEvent(73u);
                if (light.flags & LightFlagOutdoorFill) FrameEvent(74u);
            }
#endif
#ifndef DXR_COMPACT_TRACE
            if (sampled && (light.flags & LightFlagOccludeFill))
            {
                float power = FillPower(light,falloff,dot(normal,dir));
                OfferLight(state,i,RadiancePeak(light.color)*power,power,correction,
                    reservoirTotal,chosen,chosenScore,chosenAtten);
                continue;
            }
#endif
            float litFill = VisibleFill(i,light,falloff,dot(normal,dir),worldPos,normal,probePass);
            if (!probePass && litFill>0.0)
            {
#ifdef DXR_RASTER
                if (primary && (light.flags & LightFlagWindow)) ProfileEvent(102u);
#endif
            }
            diffuse += albedo * light.color * litFill;
            continue;
        }
        const float attenDist = RangeAttenuation(light, falloff);
        if (attenDist <= 0.0) continue;

        const float atten = DirectAttenuation(light, normal, dir, attenDist);
        if (atten <= 0.0) continue;
        if (!probePass) LightSample(i,3u);
#ifdef DXR_RASTER
        if (primary && (hybridInfo.x & HybridCensus))
        {
            FrameEvent(33u);
            if (light.flags & LightFlagEmergency) FrameEvent(67u);
            if (light.flags & LightFlagFixedSource) FrameEvent(68u);
            if (light.flags & LightFlagSpot) FrameEvent(69u);
            if (light.flags & LightFlagWindow) FrameEvent(70u);
            if (light.flags & LightFlagVehicle) FrameEvent(71u);
        }
#endif
#ifdef DXR_COMPACT_TRACE
        // Driver fallback. Keep direct lighting without the extra local shadow and sign rays.
        if (!probePass) LightSample(i,7u);
        diffuse += albedo * light.color * atten;
#else
        // Small phased sources can sit next to their own housing. Test the
        // centre every frame so neither rank changes nor area jitter blink them.
        if (reference || (light.flags & LightFlagEmergency) ||
            ((giMode & RasterIndependent) && (light.flags & LightFlagFixedSource)) ||
            (primary && sampled && (light.flags & LightFlagVehicle)))
        {
            float3 fromSurface = toLight-lift;
            float reach = length(fromSurface);
            if (!SecondaryShadow(worldPos+lift,fromSurface/max(reach,1e-5),
                ShadowReach(reach,0.35),1u,probePass,shadowMin,i,primary ? 97u : (diffuseBounce ? 98u : 99u)))
            {
                if (!probePass) LightSample(i,7u);
                float3 rad = light.color * atten;
                if (reference && hit.t < 20.0 && reach > 0.4)
                    rad *= LightTransmission(worldPos+lift,fromSurface/reach,shadowMin,ShadowReach(reach,0.35));
                ShadeLocalMaterial(hit,worldPos,viewDir,dir,rad,f0,hitRoughness,diffuse,highlight);
            }
            else if (!probePass) LightSample(i,6u);
            continue;
        }
        float score = RadiancePeak(light.color) * atten;
        if (sampled)
        {
            OfferLight(state,i,score,atten,correction,reservoirTotal,chosen,chosenScore,chosenAtten);
            continue;
        }
        uint idx = i;
        float aVal = atten;
        if (score > bestScore[lastRank])
        {
            const uint oldIdx = best[lastRank];
            const float oldScore = bestScore[lastRank];
            const float oldAtten = bestAtten[lastRank];
            // Constant component writes avoid a dynamically indexed local array.
            // A tie keeps the earlier light ahead of the new arrival.
            [unroll] for (uint k = 3u; k > 0u; --k)
            {
                if (k > lastRank) continue;
                if (score > bestScore[k-1u])
                {
                    best[k] = best[k-1u]; bestScore[k] = bestScore[k-1u]; bestAtten[k] = bestAtten[k-1u];
                }
                else if (score > bestScore[k])
                {
                    best[k] = idx; bestScore[k] = score; bestAtten[k] = aVal;
                }
            }
            if (score > bestScore.x)
            {
                best.x = idx; bestScore.x = score; bestAtten.x = aVal;
            }
            idx = oldIdx; score = oldScore; aVal = oldAtten;
        }
        if (idx != 0xffffffffu && score > 0.0)
        {
            if ((primary && !directOnly && !reuseDirect) || storefront)
            {
                const float3 rad = lights[idx].color * aVal;
                diffuse += albedo * rad;
                if (primary)
                    highlight += rad * GgxHighlight(normal, viewDir, lights[idx].position - worldPos, f0, hitRoughness);
                continue;
            }
            reservoirTotal += score;
            if (Random(state) * reservoirTotal < score)
            {
                chosen = idx;
                chosenScore = score;
                chosenAtten = aVal;
            }
        }
#endif
    }

#ifndef DXR_COMPACT_TRACE
    float3 fixedDiffuse = diffuse;
    float3 fixedHighlight = highlight;
    // Use the same shadow radius across ranks to avoid visibility changes
    // under subpixel jitter. Secondary rays test the dominant source.
    // Ranks are sorted. Share one shadow and pane traversal across them.
    [loop]
    for (uint rank = 0; rank < 4; ++rank)
    {
        if (bestScore[rank] <= (reflectedPt ? 0.0 : 0.002)) break;
        const LocalLight light = lights[best[rank]];
        const float3 toLight = light.position - worldPos;
        const float dist = length(toLight);
        const float areaRadius = LampRadius(light);
        float3 rad = light.color * bestAtten[rank];
        const bool nrdActive = (giMode & RasterNrd) != 0u;
        const bool shadowTest = primary ? (hit.t < 55.0) : (rank == 0u && (reflectedPt || hit.t < 50.0));
        if (shadowTest)
        {
            if (reflectedPt) SamplingEvent(ReflectedDominant);
            float3 samplePos = light.position;
            if (primary && dist > areaRadius * 2.0 && (nrdActive || directOnly))
            {
                float3 lAxis = toLight / max(dist, 1e-4);
                float3 tU = normalize(abs(lAxis.z) < 0.9 ? cross(lAxis, float3(0,0,1)) : cross(lAxis, float3(1,0,0)));
                float3 tV = cross(lAxis, tU);
                float u1 = Random(state);
                float u2 = Random(state) * 6.2831853;
                float r = sqrt(u1) * areaRadius;
                samplePos += (tU * cos(u2) + tV * sin(u2) * ((light.flags & LightFlagWindow) ? 0.55 : 1.0)) * r;
            }
            float3 shadowOrigin = worldPos + lift;
            const float3 toSample = samplePos - shadowOrigin;
            const float sampleDist = length(toSample);
            float3 shadowDir = toSample / max(sampleDist,1e-5);
            float limit = ShadowReach(sampleDist,0.35);
#ifdef DXR_RASTER
            // The loop rank is uniform among the lanes still participating.
            if (primary) ProfileEvent(75u+rank);
            float mappedLamp = HybridLamp(best[rank],shadowOrigin,RayFace(hit));
            if (primary)
            {
                if (mappedLamp >= 0.0) ProfileEvent(41u);
                else ProfileEvent(42u);
            }
            [branch] if (mappedLamp >= 0.0)
            {
                if (!probePass) LightSample(best[rank],4u);
                if (mappedLamp <= 0.0) { if (!probePass) LightSample(best[rank],6u); continue; }
                rad *= mappedLamp;
            }
            else if (reuseDirect && !rank && !(light.flags & LightFlagVehicle))
            {
                if (OccludesSegment(gLampBlocker,shadowOrigin,shadowDir,limit)) { ProfileEvent(43u); LightSample(best[rank],6u); continue; }
                bool building;
                CountShadowQuery(best[rank],97u);
                if (QueryBlocker(shadowOrigin,shadowDir,limit,building,gLampBlocker,shadowMin)) { LightSample(best[rank],6u); continue; }
            }
            else
#endif
            if (SecondaryShadow(shadowOrigin,shadowDir,limit,1u,probePass,shadowMin,best[rank],
                primary ? 97u : (diffuseBounce ? 98u : 99u)))
            {
                if (!probePass) LightSample(best[rank],6u);
                continue;
            }
            bool throughPane = (giMode & RasterIndependent) && rank == 0u;
            if (hit.t < 20.0 && sampleDist > 0.4 && (throughPane ||
                (!diffuseBounce && hitRoughness < 0.35 && (primary ? rank < 2u : budgetPressure < 0.5))))
            {
#ifdef DXR_RASTER
                if (primary) ProfileEvent(79u);
#endif
                rad *= LightTransmission(shadowOrigin,shadowDir,shadowMin,limit);
            }
        }
        const float3 lDir = toLight / max(dist, 1e-4);
        float areaRough = saturate(hitRoughness + areaRadius / max(2.0 * dist, 0.5));
        if (!probePass && any(rad>0.0)) LightSample(best[rank],7u);
        ShadeLocalMaterial(hit,worldPos,viewDir,lDir,rad,f0,areaRough,diffuse,highlight);
    }
#ifdef DXR_RASTER
    [branch] if (reuseDirect && !gMovingBlocker && reservoirTotal > 0.0)
    {
        // Only a nonempty light tail can use the three spatial proposals.
        uint4 candidates = LampCandidates();
        const float freshTotal = reservoirTotal;
        // Each candidate represents M previous tail estimates. Re-evaluate the
        // selected lamp at this receiver and exclude its exact lights.
        uint count = 1u;
        [loop] for (uint j=0;j<4u;++j)
        {
            uint packed = candidates[j];
            uint m = min((packed>>8u)&15u,j ? 2u : 6u);
            if (!m) continue;
            uint id = CurrentLightIndex(packed & 255u);
            if (id >= lightCount || id == best[0] || id == best[1] || id == best[2] || id == best[3]) continue;
            LocalLight l = lights[id];
            if ((l.flags & (LightFlagFill | LightFlagEmergency)) ||
                ((giMode & RasterIndependent) && (l.flags & LightFlagFixedSource)) || (l.halfSpacing > 0.0 && (l.flags & LightFlagSpot))) continue;
            float3 delta = l.position-worldPos;
            float d2 = dot(delta,delta);
            float range = 1.0-d2*l.inverseRadius*l.inverseRadius;
            if (d2 <= 0.04 || range <= 0.0) continue;
            float atten = DirectAttenuation(l,normal,delta*rsqrt(d2),RangeAttenuation(l,range));
            float score = RadiancePeak(l.color)*atten;
            // Limit stale multiplicities after a change of support or intensity.
            float proposal = score*f16tof32(packed>>16u);
            if (proposal < 0.25*freshTotal || proposal > 4.0*freshTotal) continue;
            float w = proposal*m;
            if (!isfinite(w) || w <= 0.0) continue;
            reservoirTotal += w;
            count += m;
            if (Random(state)*reservoirTotal < w)
            {
                chosen = id;
                chosenScore = score;
                chosenAtten = atten;
            }
        }
        reservoirTotal /= float(count);
        if (chosenScore > 0.002 && chosen < 256u)
            gSelectedLamp = chosen | (count<<8u) | (f32tof16(min(65504.0,reservoirTotal/chosenScore))<<16u);
    }
#endif
    if (emitterWeight > 0.0 && (!diffuseBounce || !directOnly) && (flags & FlagEmissive) && (flags & FlagHasEmissive))
    {
        float unused, scale;
        float4 guide;
        diffuse += emitterWeight * albedo * SampleEmitter(worldPos+lift,normal,0.0,state,unused,false,
            reuseDirect && chosenScore > 0.002 ? reservoirTotal : 0.0,scale,guide,16.0);
        reservoirTotal *= scale;
    }
    if (sampled && chosen != 0xffffffffu)
    {
        const LocalLight fillLight = lights[chosen];
        if (fillLight.flags & LightFlagFill)
        {
            float3 delta = fillLight.position-worldPos;
            float d2 = dot(delta,delta);
            float falloff = 1.0-d2*fillLight.inverseRadius*fillLight.inverseRadius;
            float lit = VisibleFill(chosen,fillLight,falloff,dot(normal,delta*rsqrt(d2)),worldPos,normal,false);
            diffuse += albedo*fillLight.color*(lit*reservoirTotal/chosenScore);
#ifdef DXR_RASTER
            if (primary && lit>0.0 && (fillLight.flags & LightFlagWindow)) ProfileEvent(102u);
#endif
            chosen = 0xffffffffu;
        }
    }
    if (chosen != 0xffffffffu && chosenScore > ((sampled || reflectedPt) ? 0.0 : 0.002) && reservoirTotal > 0.0)
    {
#ifdef DXR_RASTER
        if (primary) ProfileEvent(35u);
#endif
        if (reflectedPt) SamplingEvent(ReflectedTail);
        const LocalLight light = lights[chosen];
        const float3 toLight = light.position - worldPos;
        const float dist = length(toLight);
        float3 fromSurface = toLight-lift;
        float reach = length(fromSurface);
        float3 shadowDir = fromSurface/max(reach,1e-5);
        float limit = ShadowReach(reach,0.35);
        float visibility = (!sampled && !reuseDirect && !reflectedPt && hit.t >= 35.0) ? 1.0 : -1.0;
#ifdef DXR_RASTER
        if (visibility < 0.0)
        {
            visibility = HybridLamp(chosen,worldPos+lift,RayFace(hit));
            if (!probePass && visibility>=0.0) LightSample(chosen,4u);
        }
#endif
        if (visibility < 0.0)
            visibility = SecondaryShadow(worldPos+lift,shadowDir,limit,1u,probePass,shadowMin,chosen,
                primary ? 97u : (diffuseBounce ? 98u : 99u)) ? 0.0 : 1.0;
        if (!probePass && visibility<=0.0) LightSample(chosen,6u);
        if (visibility > 0.0)
        {
            float3 rad = light.color * (visibility * chosenAtten * reservoirTotal / chosenScore);
            // A reselected light can be on the other side of a sheet.
            // Apply transmission on the current connection after selection.
            if ((sampled || reuseDirect || reflectedPt) && hit.t < 20.0 && reach > 0.4)
                rad *= LightTransmission(worldPos+lift,shadowDir,shadowMin,limit);
            if (!probePass && any(rad>0.0)) LightSample(chosen,7u);
            ShadeLocalMaterial(hit,worldPos,viewDir,toLight/max(dist,1e-4),rad,f0,hitRoughness,diffuse,highlight);
        }
    }
#endif

    // Hue-preserving specular rolloff (FEAR 6ed9d59 / 0605663)
    float specScale = 0.15 / (1.0 + RadiancePeak(highlight) * 0.18);
#ifndef DXR_COMPACT_TRACE
    if (primary && (giMode & RasterNrd))
    {
        float3 scattered = (diffuse - fixedDiffuse) * (1.0 - f0) * (1.0 - hit.metallic);
        float broad = smoothstep(0.25, 0.55, hitRoughness);
        gSampledLocal = max(0.0, scattered + (highlight - fixedHighlight) * (specScale * broad));
    }
#endif
    if (areaCount && (flags & FlagEmissive))
    {
        uint areaSeed = primary ? 0x85ebca6bu : Hash(asuint(worldPos.x) ^ asuint(worldPos.y) ^ frame);
        diffuse += albedo * EditedLight(worldPos + normal*0.04, normal, areaSeed);
    }
    highlight *= specScale;
#ifdef DXR_RASTER
    if (primary && (splitOptions.x >> 8u) == CameraLocal)
        gCameraDirect += diffuse * (1.0-f0) * (1.0-hit.metallic) + highlight;
#endif
    const float3 ibl = SurfaceSkySpecular(normal,viewDir,hitRoughness,f0);
    // Hybrid camera mode traces glossy reflections directly, so keep analytic
    // environment weight on diffuse ambient only without double-counting sky IBL.
    const float iblWeight = (primary && ambientWeight < 1.0) ? 0.0 : environmentWeight;
    return max(diffuse * (1.0 - f0) * (1.0 - hit.metallic) + highlight + ibl * iblWeight + separateLight, 0.0);
}

bool ScreenLightAt(float3 worldPos, float3 eye, float spread, bool storefront, bool ticker, out float3 light, out float confidence, bool paintHit = false)
{
    light = 0.0;
    confidence = 0.0;
    if (!ticker && storefront && (flags & FlagHasGlassSceneColor) == 0u) return false;
    // Only XY and W are needed for perspective projection. Omit the view translation.
    const float3 relativeHit = worldPos - eye;
    const float4 clip = mul(worldToClip, float4(relativeHit, 0.0));
    if (clip.w <= 0.01) return false;
    const float2 ndc = clip.xy / clip.w;
    if (any(abs(ndc) >= 1.0)) return false;
    const float2 pixelF = (ndc * float2(0.5, -0.5) + 0.5) * float2(renderSize) + jitter;
    const int2 pixel = int2(floor(pixelF));
    if (any(pixel < 0) || any(pixel >= int2(renderSize))) return false;

    bool valid;
    const float3 seen = RelativeWorldAt(pixel, valid);
    if (!valid) return false;
    const float expected = length(relativeHit);
    const float mismatch = abs(length(seen) - expected);
    // A pane or the far side of the door can sit inside the usual
    // tolerance. Reject a different material before borrowing its shadows.
    if (paintHit && (uint(materialId[pixel] * 255.0 + 0.5) & 7u) != 2u) return false;
    const float tolerance = paintHit ? max(0.045,0.006*expected) : max(0.15, 0.025 * expected);
    if (mismatch > tolerance) return false;

    const float edge = 1.0 - max(abs(ndc.x), abs(ndc.y));
    confidence = (1.0 - smoothstep(tolerance * 0.5, tolerance, mismatch)) * smoothstep(0.0, storefront ? 0.06 : 0.04, edge);
    // History may lack the late ticker replay. Use the current HDR
    // image only on the depth-tested backing. Do not cache moving letters or
    // smear their one-pixel strokes with the normal rough-surface prefilter.
    if (ticker)
    {
        light = clamp(sceneColor[pixel].rgb, 0.0, 16.0);
        return true;
    }
    if (storefront && spread <= 0.0)
    {
        light = max(glassSceneColor[pixel].rgb, 0.0);
        return true;
    }
    // The pre-fog scene is the same colour source SSR stored for this frame. Fall back to the upscaler input only
    // when the optional pre-fog copy is unavailable.
    const bool hasPreFog = (flags & FlagHasGlassSceneColor) != 0u;
    light = clamp(hasPreFog ? glassSceneColor[pixel].rgb : sceneColor[pixel].rgb, 0.0, 8.0);
    // Resolve subpixel hits on polished paint and the windscreen bounce
    // around texel centres. Reject neighbours on a different depth layer.
    [branch] if (!storefront && spread <= 0.002)
    {
        const float2 offset = frac(pixelF) - 0.5;
        const int2 stepDir = int2(sign(offset));
        const float2 f = abs(offset);
        float weight = (1.0 - f.x) * (1.0 - f.y);
        float3 sum = light * weight;
        [unroll] for (int i = 1; i <= 3; ++i)
        {
            const int2 side = int2(i & 1, i >> 1);
            const int2 tap = pixel + side * stepDir;
            if (any(tap < 0) || any(tap >= int2(renderSize))) continue;
            if (paintHit && (uint(materialId[tap] * 255.0 + 0.5) & 7u) != 2u) continue;
            bool tapValid;
            const float3 other = RelativeWorldAt(tap, tapValid);
            if (!tapValid || abs(length(other) - length(seen)) > max(0.03, expected * 0.005)) continue;
            const float2 w = lerp(1.0 - f, f, float2(side));
            sum += clamp(hasPreFog ? glassSceneColor[tap].rgb : sceneColor[tap].rgb, 0.0, 8.0) * (w.x * w.y);
            weight += w.x * w.y;
        }
        light = sum / weight;
        return true;
    }
    const float radius = clamp(spread * length(worldToClip[1].xyz) * float(renderSize.y) / clip.w, storefront ? 0.0 : 1.0, 8.0);
    [branch]
    if (radius >= 0.75)
    {
        float3 sum = light * 2.0;
        float weight = 2.0;
        [unroll]
        for (int i = 0; i < 4; ++i)
        {
            const float2 axis = i < 2 ? float2(1.0, 0.0) : float2(0.0, 1.0);
            const int2 tap = int2(round(pixelF + axis * ((i & 1) ? -radius : radius)));
            if (any(tap < 0) || any(tap >= int2(renderSize))) continue;
            bool tapValid;
            const float3 tapSeen = RelativeWorldAt(tap, tapValid);
            const float w = tapValid ? saturate(1.0 - abs(length(tapSeen) - expected) / max(0.15, 0.02 * expected)) : 0.0;
            sum += clamp(hasPreFog ? glassSceneColor[tap].rgb : sceneColor[tap].rgb, 0.0, 8.0) * w;
            weight += w;
        }
        light = sum / weight;
    }
    return true;
}

uint ScreenSlot(float3 position, uint slot)
{
    const LightIterator grid = BeginLights(position);
    const uint i = grid.cellBase / 2u;
    return slot ^ cacheEpoch ^ (grid.inGrid ? (cellKeys[i / 4u][i & 3u] & 0x7fffffffu) : 0u);
}

// A column carries up to eight emissive dots. The producer selects
// the number of rows and whether nearby walls may serve as a backing.
bool TickerAt(float3 hitPos, float3 viewDir, bool backing, float3 n, out float intensity)
{
    intensity = 0.0;
    const int2 tile = int2(floor((hitPos.xy - gridOrigin.xy) / 24.0));
    uint3 runs = ~0u;
    if (all(tile >= 0) && all(tile < 16))
        runs = tickerCells[tile.y * 16 + tile.x].xyz;
    else if (!backing)
        return false;
    [loop]
    while (any(runs))
    {
        const uint word = runs.x ? 0u : (runs.y ? 1u : 2u);
        const uint i = word * 32u + firstbitlow(runs[word]);
        runs[word] &= runs[word] - 1u;
        if (i >= min(tickerInfo.x, 96u)) break;
        const TickerRun run = tickerRuns[i];
        if (!(run.pitch > 0.0)) continue;
        const float3 relative = hitPos - run.origin;
        const uint columns = run.range >> 16;
        const float2 axis = run.columnStep.xy;
        const float2 normal = float2(-axis.y, axis.x);
        const float facing = dot(viewDir.xy, normal);
        if (abs(facing) < 1e-5) continue;
        const float t = -dot(relative.xy, normal) / facing;
        // Some marquees are part of the building atlas. Require a close,
        // parallel wall before replacing a small patch of an untagged facade.
        if (!backing)
        {
            if (abs(t) > clamp(3.0 * run.pitch, 0.15, 0.5)) continue;
            if (abs(dot(n.xy, normal)) < 0.85 * length(normal)) continue;
        }
        else if (abs(t) > max(0.5, 3.0 * run.pitch)) continue;
        const float3 local = relative + t * viewDir;
        const float u = dot(local.xy, axis) / dot(axis, axis);
        const float v = (u * run.columnStep.z - local.z) / run.pitch;
        const int2 cell = int2(floor(float2(u, v) + 0.5));
        int rows = (tickerInfo.w & 128u) ? int((tickerInfo.w>>4u)&7u)+1 : 8;
        if (cell.x < 0 || cell.x >= int(columns) || cell.y < 0 || cell.y >= rows) continue;
        const uint col = (run.range & 65535u) + uint(cell.x);
        if (col >= min(tickerInfo.y, 4096u)) continue;
        const uint bits = tickerMasks[col >> 4][(col >> 2) & 3u];
        if ((bits >> ((col & 3u) * 8u + uint(cell.y))) & 1u)
        {
            const float2 d = float2(u, v) - float2(cell);
            intensity = exp2(-12.0 * dot(d, d));
        }
        return true;
    }
    return false;
}

bool ShadeTicker(HitInfo hit, float3 hitPos, float3 viewDir, out float3 colour)
{
    colour = 0.0;
    bool project = hit.staticBuilding && (tickerInfo.w & 8u);
    if ((!hit.ticker && !project) || !tickerInfo.x) return false;
    float intensity;
    if (!TickerAt(hitPos, viewDir, hit.ticker, hit.worldNormal, intensity)) return false;
    uint rgb = tickerInfo.w>>8u;
    float3 radiance = (tickerInfo.w & 128u) ? float3(rgb&255u,(rgb>>8u)&255u,rgb>>16u)/24.0 : 1.0;
    colour = hit.albedo * ambientColor * ambientScale + radiance * intensity;
    return true;
}

float3 ShadeHit(inout HitInfo hit, float3 hitPos, float3 eye, float3 viewDir, float spread, bool storefront, out float confidence, float screenCacheWeight = 1.0, bool reflection = false)
{
#ifndef DXR_COMPACT_TRACE
    float3 tickerColour;
    [branch]
    if (ShadeTicker(hit, hitPos, viewDir, tickerColour))
    {
        hit.dynamic = true;
        hit.ticker = true;
        confidence = 1.0;
        return tickerColour;
    }
#endif
    const bool road = (hit.family & 8388608u) != 0u;
    const float3 gridPos = hitPos * (road ? 4.0 : 2.0);
    const uint surfaceSlot = hit.slot ^ (road ? 0x68bc21ebu : 0u);
    float3 screenLight = 0.0;
    confidence = 0.0;
    bool onScreen = false;
    if (!hit.customPbr)
    {
        const bool paintHit = !(qualityFlags & 536870912u) && reflection && (hit.family & 2048u) && !storefront;
        onScreen = ScreenLightAt(hitPos, eye, paintHit ? min(spread,0.002) : spread,
            storefront, hit.ticker, screenLight, confidence, paintHit);
    }
    if (onScreen)
    {
        if (confidence < 1.0)
            return lerp(RebuiltLight(hit, hitPos, viewDir, SurfaceLightOptions(reflection, storefront)), screenLight, confidence);
        // Cache approximate irradiance on static surfaces. Restore local texture detail at lookup.
        if (!storefront && !hit.dynamic)
        {
            const int3 cell = int3(round(gridPos));
            StoreRadiance(RadianceKey(cell, ScreenSlot(hitPos, surfaceSlot), hit.worldNormal, hit.frontFace), screenLight / max(hit.albedo, 0.12));
        }
        return screenLight;
    }

    float3 cachedLight = 0.0;
    float cacheBlend = 0.0;
    if (!hit.customPbr && !storefront && !hit.dynamic && screenCacheWeight > 0.0)
    {
        // Tetrahedral interpolation is continuous across cell faces with
        // four lookups. Sort the fractional coordinates, breaking ties XYZ.
        const int3 cell = int3(floor(gridPos));
        float3 f = frac(gridPos);
        float sum = f.x + f.y + f.z;
        // Stepping an axis toggles only its contribution to the hash.
        // Derive all four keys from three multiplies and one surface tag.
        uint3 xyz = asuint(cell) * RadiancePrimes;
        uint3 stride = xyz ^ (xyz + RadiancePrimes);
        SortCacheAxes(f,stride);
        const float mid = clamp(sum - f.x - f.z, f.z, f.x);
        const float4 weights = float4(1.0 - f.x, f.x - mid, mid - f.z, f.z);
        uint base = xyz.x ^ xyz.y ^ xyz.z ^ RadianceSurface(ScreenSlot(hitPos, surfaceSlot), hit.worldNormal, hit.frontFace);
        uint4 keys = base ^ uint4(0u,stride.x,stride.x ^ stride.y,stride.x ^ stride.y ^ stride.z);
        float3 cachedSum = 0.0;
        float cachedWeight = 0.0;
        [unroll]
        for (int i = 0; i < 4; ++i)
        {
            if (weights[i] == 0.0) continue;
            float3 cached;
            if (ReadRadiance(Hash(keys[i]), cached, road ? 12u : 45u))
            {
                cachedSum += cached * weights[i];
                cachedWeight += weights[i];
            }
        }
        if (cachedWeight > 0.0)
        {
            cachedLight = cachedSum / cachedWeight * max(hit.albedo, 0.12);
            cacheBlend = screenCacheWeight * smoothstep(0.05, 0.50, cachedWeight);
            if (cacheBlend >= 1.0) return cachedLight;
        }
    }

    uint writeMode = 0u, writeKey = 0u;
    // A separate 2 MiB region stores irradiance on matte static triangles.
    // Quantized view and normal bins limit changes in the weak specular term.
    // Both words carry the tag so competing writers cannot refresh a stale key.
#ifndef DXR_COMPACT_TRACE
    if (!(qualityFlags & 128u) && hit.staticBuilding && !hit.dynamic && !hit.foliage &&
        !hit.ticker && !hit.customPbr && !storefront && hit.t > 2.0 &&
        hit.roughness >= 0.48 && hit.metallic < 0.05 && hit.specular <= 0.08 &&
        !areaCount && !debugView && screenCacheWeight >= 1.0 && cacheBlend < 0.05)
    {
        CountEvent(53);
        uint material = Hash(hit.triangleKey ^ Hash(hit.slot) ^ Hash(hit.diffuseSlot) ^ (frame / 262143u));
        uint salt = ScreenSlot(hitPos,material) ^ RadianceSurface(hit.family,viewDir,hit.frontFace);
        uint key = RadianceKey(int3(floor(hitPos * (road ? 8.0 : 4.0))),salt,hit.worldNormal,hit.frontFace);
        uint2 at = uint2((key & 1023u)*2u,1024u+((key >> 10u) & 255u));
        uint tag = key >> 18u;
        uint packed = radianceCache[at];
        uint stamp = radianceCache[at+uint2(1,0)];
        uint now = frame % 262143u + 1u;
        uint then = stamp >> 14u;
        float3 scale = max(hit.albedo,0.12);
        if ((flags & FlagHistoryValid) && then && now >= then && now-then <= (road ? 3u : 10u) &&
            (stamp & 16383u) == tag && (packed >> 18u) == tag)
        {
            CountEvent(54);
            float3 rgb = float3(packed & 63u,(packed>>6u)&63u,(packed>>12u)&63u)/63.0;
            return UnpackCacheHdr(rgb)*4.0*scale;
        }
        writeMode = 2u;
        writeKey = key;
    }
#endif
    // Short-lived off-screen lighting includes visibility of the sun and brightest
    // local light. Keep it separate from the long-lived screen-derived irradiance.
    if (!writeMode && !hit.dynamic && ((flags & FlagAdaptive) || budgetPressure > 0.0) &&
        hit.t > (storefront ? 35.0 : 20.0) && hit.roughness > 0.3)
    {
        const LightIterator grid = BeginLights(hitPos);
        if (grid.inGrid)
        {
            const uint i = grid.cellBase / 2u;
            const uint salt = (cellKeys[i / 4u][i & 3u] & 0x7fffffffu) ^ cacheEpoch ^ (storefront ? 0x7d91386du : 0x7345a339u);
            const uint key = RadianceKey(int3(round(hitPos * 2.0)), hit.slot ^ salt, hit.worldNormal, hit.frontFace);
            float3 cached;
            if (ReadRadiance(key, cached, hit.t > 60.0 ? 6u : 3u))
                return cached * max(hit.albedo, 0.12);
            writeMode = 1u;
            writeKey = key;
        }
    }
    // Share the expensive off-screen traversal across all miss paths.
    float3 rebuilt = RebuiltLight(hit, hitPos, viewDir, SurfaceLightOptions(reflection, storefront));
    if (!writeMode) return lerp(rebuilt,cachedLight,cacheBlend);
    float3 irradiance = rebuilt / max(hit.albedo,0.12);
    if (writeMode == 1u) StoreRadiance(writeKey,irradiance);
#ifndef DXR_COMPACT_TRACE
    else if (all(isfinite(irradiance)))
    {
        uint2 at = uint2((writeKey & 1023u)*2u,1024u+((writeKey >> 10u) & 255u));
        uint tag = writeKey >> 18u;
        uint now = frame % 262143u + 1u;
        uint3 rgb = uint3(round(saturate(PackCacheHdr(irradiance*0.25))*63.0));
        uint unused;
        InterlockedExchange(radianceCache[at],(tag<<18u)|(rgb.b<<12u)|(rgb.g<<6u)|rgb.r,unused);
        InterlockedExchange(radianceCache[at+uint2(1,0)],(now<<14u)|tag,unused);
    }
#endif
    return rebuilt;
}

// The shared scene colour can already contain the forward lens draw.
// Only the part rebuilt off screen needs the full additive contribution.
float3 VisibleEmission(float3 base, float4 emission, uint tag, float screenWeight)
{
    const float3 background = base * emission.a;
    const uint replay = tag == SirenTag ? 4u : tag >= FirstBandTag && tag < FirstLampTag ? 2u :
                        tag >= FirstControlTag && tag < FirstBandTag ? 1u : 0u;
    if ((tickerInfo.w & replay) && (flags & FlagHasGlassSceneColor) && screenWeight > 0.0)
        return emission.rgb - min(background, emission.rgb * screenWeight);
    return emission.rgb;
}

float3 CompositeThroughPanes(RayDesc ray, float reach, uint mask, float3 background,
    float4 emission, float source, uint tag, float screenWeight)
{
    float3 sourceTint, surfaceLight;
    float3 through = PanePair(ray,reach,source,emission.a,mask,sourceTint,surfaceLight);
    // Remove any screen-space duplicate before applying glass attenuation.
    float3 emitted = VisibleEmission(background,emission,tag,screenWeight);
    return background*emission.a*through + emitted*sourceTint + surfaceLight;
}

static const uint FlagFog = 1u << 29;

// One previous triangle per ray type and column. Only a verified
// intersection can skip traversal, even if the brightest lamp changes.
bool FogShadow(float3 p, float3 dir, float limit, inout uint hint)
{
    if (disabledOptimizations & 16384u) return TraceShadowAny(p,dir,limit);
    CountEvent(42);
    if (OccludesSegment(hint,p,dir,limit))
    {
        CountEvent(43);
        return true;
    }
    bool building;
    return QueryBlocker(p,dir,limit,building,hint);
}

LightIterator BeginFogLights(float3 p, out uint fogSlice)
{
    LightIterator it = BeginLights(p);
    // The async volume starts before BuildLightGrid. Only read immutable
    // constants here. Dense tree nodes retain their original visit order.
    fogSlice = 9u;
#ifndef DXR_DIRECT_TRACE
    if (fogMaskEnabled && it.inGrid && !it.tree)
    {
        uint cell = it.cellBase >> 1u;
        uint packed = fogWordMasks[cell >> 4u][(cell >> 2u) & 3u];
        it.pendingWords = (packed >> (8u * (cell & 3u))) & 255u;
        int slab = int(floor((p.z - eyePosition.z + 48.0) / 12.0));
        fogSlice = slab >= 0 && slab < 8 ? uint(slab) : 8u;
        // The high byte is the union of occupied slabs for this XY cell.
        // Outside the slab range keep the unbounded ninth height mask.
        if (fogSlice < 8u)
        {
            uint slabs = windowMasks[cell >> 2u][cell & 3u] >> 24u;
            if (!(slabs & (1u << fogSlice))) it.pendingWords = 0u;
        }
    }
#endif
    return it;
}

float3 FogAperturePower(LocalLight lamp, float3 delta)
{
    float d2 = dot(delta,delta);
    float distanceSq = d2 * lamp.inverseRadius * lamp.inverseRadius;
    float range = 1.0 - distanceSq;
    if (d2 < 0.01 || range <= 0.0) return 0.0;
    float3 l = delta * rsqrt(d2);
    float power = DirectAttenuation(lamp,l,l,RangeAttenuation(lamp,range));
    if (lamp.flags >> 22u)
    {
        float radius = float((lamp.flags >> 13u) & 511u) / 256.0;
        float gain = float(lamp.flags >> 22u) / 32.0;
        float weight = saturate(1.0 - distanceSq / max(radius*radius,1e-6));
        power *= 1.0 + gain * weight * weight;
    }
    return lamp.color * power;
}

float3 FogLamp(float3 p, inout uint hint, bool volume)
{
    if (!lightCount || (fogMaskEnabled && !fogHasLamp)) return 0.0;
    uint fogSlice;
    LightIterator it = BeginFogLights(p,fogSlice);
    float strongest = 0.0;
    float3 direct = 0.0, target = p;
    uint i;
    [loop]
    while (NextLight(it,i,strongest,fogSlice))
    {
        const LocalLight light = lights[i];
        if (light.flags & LightFlagFill) continue;
        const float3 c = FogAperturePower(light,light.position-p);
        if (RadiancePeak(c) > strongest)
        {
            strongest = RadiancePeak(c);
            target = light.position;
            direct = c;
        }
    }
    if (strongest > 0.002)
    {
        const float3 delta = target - p;
        float distanceToLamp = length(delta);
        if (distanceToLamp <= 0.4) return direct;
        float3 dir = normalize(delta);
        float limit = distanceToLamp - 0.35;
        bool blocked;
        if (volume) blocked = FogShadow(p,dir,limit,hint);
        else blocked = TraceShadowAny(p,dir,limit);
        if (!blocked) return direct;
    }
    return 0.0;
}

// Integrate extinction and extra direct light over the same air profile.
// The mean transmittance estimate needs no second exponential and remains
// defined when aerial perspective already accounts for all extinction.
float2 AirWeights(float3 p, float ds)
{
    float variation = 1.0 + 0.18 * sin(dot(p.xy, float2(0.075,0.043))) * sin(p.z * 0.12 + p.x * 0.045);
    float path = ds * variation * exp(-max(0.0, p.z - 5.0) * 0.023);
    float opacity = 1.0 - exp(-eyePosition.w * path);
    return float2(opacity, fogLightDensity * path * (1.0 - 0.5 * opacity));
}

// Local beams are short. Sun shafts can span the whole view, so give
// them a smaller gain and limit hot spots without changing their hue.
float3 BeamScatter(float3 lamp, float3 sun, float weight)
{
    return weight * LimitRadiance(lamp + 0.55 * sun, 2.0);
}

// Unintegrated incident light. Both queues read the last completed volume,
// only IntegrateFog writes the new one. Never reuse camera-path opacity.
RWStructuredBuffer<uint4> fogCells : register(u32);
RWStructuredBuffer<uint4> oldFogCells : register(u33);

uint FogAddress(uint2 xy, uint layer)
{
    return xy.x + 160u * (xy.y + 90u * layer);
}

bool PreviousFogCoord(float3 p, out float3 coord)
{
    coord = 0.0;
    if (fogPreviousSlices <= 0.0) return false;
    float4 clip = mul(relativeWorldToPreviousClip, float4(p - EyePosition(), 1.0));
    if (clip.w <= 0.01) return false;
    float2 uv = clip.xy / clip.w * float2(0.5,-0.5) + 0.5;
    float d = length(p - fogPreviousEye);
    if (any(uv < 0.0) || any(uv >= 1.0) || d >= 96.0) return false;
    // Midpoint of boundaries k^2 and (k+1)^2 is (k+0.5)^2 + 0.25.
    float z = sqrt(max(0.0,d * fogPreviousSlices * fogPreviousSlices / 96.0 - 0.25));
    coord = clamp(float3(uv * float2(160,90),z) - 0.5,0.0,float3(159,89,fogPreviousSlices-1.0));
    return true;
}

float4 FogIncident(uint4 cell)
{
    return float4(f16tof32(cell.x), f16tof32(cell.x >> 16u), f16tof32(cell.y), f16tof32(cell.y >> 16u));
}

uint2 PackFogIncident(float3 local, float sun)
{
    float4 v = clamp(float4(local, sun), 0.0, 64.0);
    return f32tof16(v.xz) | (f32tof16(v.yw) << 16u);
}

// Relative Henyey-Greenstein phase. dir points away from the receiver,
// towards incoming radiance. Keep the existing sun exposure at the peak.
float FogPhase(float cosine, float g)
{
    float d = max(0.01, 1.0 + g*g - 2.0*g*cosine);
    return (1.0 - g*g) * rsqrt(d) / d;
}

float FogCloudTexel(uint2 xy)
{
    uint word = fogCloudShade[xy.y >> 1u][(xy.y & 1u)*2u + (xy.x >> 2u)];
    return float((word >> (8u * (xy.x & 3u))) & 255u) / 255.0;
}

float FogSunTransmission(float3 p)
{
    if (fogCloudInvStep.x <= 0.0) return fogCloudInvStep.x < 0.0 ? fogUniformTransmission : 1.0;
    float3 d = p - EyePosition();
    float2 xy = clamp(3.5 + (d.xy - d.z * fogCloudSlope) * fogCloudInvStep,0.0,7.0);
    uint2 a = uint2(xy), b = min(a + 1u,7u);
    float2 f = frac(xy);
    float top = lerp(FogCloudTexel(a),FogCloudTexel(uint2(b.x,a.y)),f.x);
    float bottom = lerp(FogCloudTexel(uint2(a.x,b.y)),FogCloudTexel(b),f.x);
    return 1.0 - lerp(top,bottom,f.y);
}

float FogSunPhase(float cosine)
{
    if (!fogCache) return 0.18 + 0.7 * pow(saturate(cosine),8.0);
    // Two successive HG scattering events have anisotropy g squared.
    float lobe = FogPhase(cosine,0.56);
    if (!(qualityFlags & 1073741824u) && fogLightDensity > 0.0)
        lobe = lerp(lobe,FogPhase(cosine,0.72),0.18);
    float phase = 0.11 + 0.095 * lobe;
    if (!(qualityFlags & 16u))
        phase += min(0.05, 0.95 * max(0.0,eyePosition.w+fogLightDensity)) * FogPhase(cosine,0.56*0.56);
    return phase;
}

float FogLocalPhase(float3 view, uint packed)
{
    if (!packed) return 1.0;
    float2 oct = float2(packed & 255u, packed >> 8u) * (2.0 / 255.0) - 1.0;
    float cosine = dot(view,UnpackOctNormal(oct));
    float lobe = FogPhase(cosine,0.32);
    if (!(qualityFlags & 1073741824u) && fogLightDensity > 0.0)
        lobe = lerp(lobe,FogPhase(cosine,0.57),0.25);
    return 0.55 + 0.45 * lobe;
}

// Interpolate the tetrahedron enclosing the reflected point. Each vertex
// supplies its own incoming direction. Four reads cover all three axes.
bool ReflectedFogSample(float3 p, float3 view, out float4 incident)
{
    incident = 0.0;
    float3 coord;
    if (!PreviousFogCoord(p,coord)) return false;
    uint3 a = uint3(coord);
    uint3 stride = uint3(a.x < 159u ? 1u : 0u, a.y < 89u ? 160u : 0u,
                         a.z + 1u < uint(fogPreviousSlices) ? 14400u : 0u);
    float3 f = frac(coord);
    SortCacheAxes(f,stride);
    uint base = FogAddress(a.xy,a.z);
    uint4 taps = base + uint4(0u,stride.x,stride.x+stride.y,stride.x+stride.y+stride.z);
    float4 weights = float4(1.0-f.x,f.x-f.y,f.y-f.z,f.z);
    [unroll]
    for (uint j = 0u; j < 4u; ++j)
    {
        if (weights[j] == 0.0) continue;
        uint4 old = oldFogCells[taps[j]];
        // A previous police flash must never persist in a reflection.
        if (old.z & 0x8000u) return false;
        float4 value = FogIncident(old);
        if (any(value.rgb > 0.0)) value.rgb *= FogLocalPhase(view,old.w >> 16u);
        incident += value * weights[j];
    }
    return true;
}

bool SplitHeadlights(LocalLight lamp)
{
    return !(qualityFlags & 16384u) && budgetPressure < 0.6 && lamp.halfSpacing > 0.0 &&
        (lamp.flags & LightFlagSpot) && !(lamp.flags & LightFlagEmergency);
}

float3 FogLampPower(LocalLight lamp, float3 p, out float3 delta)
{
    delta = lamp.position - p;
    // A native vehicle projection can stand for both headlamps. Resolve
    // the nearer aperture before the cone test and visibility query.
    if (lamp.halfSpacing > 0.0 && (lamp.flags & LightFlagSpot))
    {
        float2 right = float2(-lamp.direction.y,lamp.direction.x);
        right *= lamp.halfSpacing * rsqrt(max(dot(right,right),1e-6));
        delta.xy += dot(delta.xy,right) > 0.0 ? -right : right;
        if (SplitHeadlights(lamp))
            return 0.5*(FogAperturePower(lamp,delta) + FogAperturePower(lamp,2.0*(lamp.position-p)-delta));
    }
    return FogAperturePower(lamp,delta);
}

struct FogReservoir
{
    uint id;
    float sum;
    uint samples;
};

void OfferFogLight(inout FogReservoir r, uint candidate, float weight, inout uint seed)
{
    r.sum += weight;
    if (Random(seed) * r.sum < weight) r.id = candidate;
}

void MergeFogLight(inout FogReservoir r, uint2 old, float3 p, float fresh, inout uint seed)
{
    uint count = min((old.x >> 8u) & 127u, 4u);
    if (!count) return;
    uint id = CurrentLightIndex(old.x & 255u);
    if (id >= lightCount) return;
    LocalLight lamp = lights[id];
    if (uint(lamp.pad.y) != (old.x >> 16u) || (lamp.flags & (LightFlagEmergency | LightFlagFill))) return;
    float3 delta;
    float power = RadiancePeak(FogLampPower(lamp,p,delta));
    float weight = power * f16tof32(old.y);
    if (weight <= 0.0 || !isfinite(weight)) return;
    CountEvent(49);
    OfferFogLight(r,id,min(weight,2.0*fresh)*float(count),seed);
    r.samples += count;
}

bool FogLampVisible(float3 p, float3 delta, inout uint hint)
{
    float d = length(delta);
    if (d <= 0.4) return true;
    return !FogShadow(p,delta/d,d-0.35,hint);
}

bool ReadFogHistory(float3 p, out uint3 cell, out uint4 history)
{
    cell = 0u;
    history = 0u;
    float3 coord;
    if (!PreviousFogCoord(p, coord)) return false;
    cell = uint3(coord + 0.5);
    history = oldFogCells[FogAddress(cell.xy,cell.z)];
    return true;
}

// One fresh importance sample of the complete light list plus temporal
// and spatial reservoirs. Visibility is always evaluated at the new point.
// Metadata stores index, sample count, flash bit, identity, W and direction.
float3 SampleFogLights(float3 p, inout uint seed, inout uint hint,
    out uint2 meta, out uint4 history, out bool hasHistory, out float3 scattered)
{
    scattered = 0.0;
    meta = 0u;
    history = 0u;
    hasHistory = false;
    if (!lightCount || (fogMaskEnabled && !fogHasLamp)) return 0.0;
    uint slice;
    LightIterator it = BeginFogLights(p,slice);
    FogReservoir r = (FogReservoir)0;
    float3 flash = 0.0, flashDelta = 0.0;
    uint i;
    [loop]
    while (NextLight(it,i,0.0,slice))
    {
        LocalLight lamp = lights[i];
        if (lamp.flags & LightFlagFill) continue;
        float3 delta;
        float3 c = FogLampPower(lamp,p,delta);
        float power = RadiancePeak(c);
        if (power <= 0.002) continue;
        if (lamp.flags & LightFlagEmergency)
        {
            if (power > RadiancePeak(flash)) { flash = c; flashDelta = delta; }
        }
        else OfferFogLight(r,i,power,seed);
    }
    float3 result = 0.0;
    if (r.sum > 0.0)
    {
        CountEvent(48);
        r.samples = 1u;
        float fresh = r.sum;
        uint3 previous;
        hasHistory = ReadFogHistory(p,previous,history);
        if (hasHistory)
        {
            MergeFogLight(r,history.zw,p,fresh,seed);
            int2 cell = int2(previous.xy);
            int2 stepXY = (seed & 1u) ? int2(1,0) : int2(0,1);
            int2 tap = cell + ((seed & 2u) ? stepXY : -stepXY);
            if (all(tap >= 0) && all(tap < int2(160,90)))
            {
                uint neighbour = FogAddress(uint2(tap),previous.z);
                uint4 adjacent = oldFogCells[neighbour];
                MergeFogLight(r,adjacent.zw,p,fresh,seed);
                // Reuse the spatial reservoir tap for one additional transport
                // step. The previous incident field includes earlier orders.
                if (!(qualityFlags & 16u) && !((adjacent.z | history.z) & 0x8000u))
                {
                    float density = max(0.0,eyePosition.w + fogLightDensity);
                    float gain = min(0.19, density * 5.0);
                    scattered = gain * LimitRadiance(FogIncident(adjacent).rgb, min(2.0,2.0*fresh));
                }
            }
        }
        LocalLight lamp = lights[r.id];
        float3 delta;
        float3 c = FogLampPower(lamp,p,delta);
        float w = min(65504.0,r.sum / (float(r.samples) * max(1e-6,RadiancePeak(c))));
        uint2 oct = uint2(round(saturate(PackOctNormal(delta)*0.5+0.5)*255.0));
        meta.x = r.id | (r.samples << 8u) | (uint(lamp.pad.y) << 16u);
        meta.y = f32tof16(w) | (oct.x << 16u) | (oct.y << 24u);
        if (SplitHeadlights(lamp))
        {
            // Visibility belongs to each aperture. The reservoir still
            // proposes the pair once, with its combined unoccluded power.
            float3 other = 2.0*(lamp.position-p)-delta;
            float3 a = FogAperturePower(lamp,delta);
            float3 b = FogAperturePower(lamp,other);
            if (any(a > 0.0) && !FogLampVisible(p,delta,hint)) a = 0.0;
            uint secondHint = hint;
            if (any(b > 0.0) && !FogLampVisible(p,other,secondHint)) b = 0.0;
            if (!(qualityFlags & 1073741824u))
            {
                // Both the camera and reflected volume must see the direction
                // of the surviving headlamp when a post hides its partner.
                float3 source = delta * RadiancePeak(a) + other * RadiancePeak(b);
                if (dot(source,source) > 1e-8)
                {
                    uint2 direction = uint2(round(saturate(PackOctNormal(source)*0.5+0.5)*255.0));
                    meta.y = (meta.y & 65535u) | (direction.x << 16u) | (direction.y << 24u);
                }
            }
            result = LimitRadiance((a+b)*(0.5*w),8.0);
        }
        else if (FogLampVisible(p,delta,hint)) result = LimitRadiance(c*w,8.0);
    }
    if (any(flash > 0.0))
    {
        meta.x |= 0x8000u;
        uint flashHint = 0u;
        if (FogLampVisible(p,flashDelta,flashHint)) result += flash;
    }
    return result;
}

// Choose a nearby sign by projected area. The guided ray resolves its
// animated texture, colour and occlusion, including cutouts in front of it.
float3 FogSign(float3 p)
{
    if (!(flags & FlagEmissive) || !(flags & FlagHasEmissive)) return 0.0;
    int2 cell = int2(floor((p.xy - gridOrigin.xy - 64.0) / 8.0));
    if (any(cell < 0) || any(cell >= 32)) return 0.0;
    uint4 ids = SpatialGuides(cell.y * 32 + cell.x,p.z);
    if (!any(ids)) return 0.0;
    float best = 0.0, solidAngle = 0.0;
    float3 delta = 0.0;
    [unroll]
    for (uint j = 0u; j < 4u; ++j)
    {
        if (!ids[j]) continue;
        NeeTriangle tri = neeTriangles[max(1u,ids[j])-1u];
        bool rect = tri.radius < 0.0;
        float3 d = tri.p - p + (tri.u + tri.v) * (rect ? 0.5 : 1.0/3.0);
        float d2 = dot(d,d);
        if (d2 < 0.04 || d2 > 256.0) continue;
        float projected = (rect ? 1.0 : 0.5) * abs(dot(cross(tri.u,tri.v),d)) * rsqrt(d2);
        float angle = projected / (d2 + tri.area);
        if (angle * tri.gain > best)
        {
            best = angle * tri.gain;
            delta = d;
            solidAngle = angle;
        }
    }
    if (best < 0.01) return 0.0;
    RayDesc ray;
    ray.Origin = p;
    ray.TMin = 0.035;
    ray.TMax = length(delta) + 0.03;
    ray.Direction = normalize(delta);
    float t;
    CountEvent(20);
    float3 emitted = TraceLightingEmission(ray,ray.TMax,t,true).rgb;
    if (t <= 0.0 || !any(emitted > 0.0)) return 0.0;
    CountEvent(21);
    return emitted * (solidAngle / 3.141593);
}

// Only integrate from the reflector to the reflected object. The camera
// segment is already in ResolveLighting. Alpha attenuates sharp sources too.
bool HasSegmentFog(float reach)
{
    return (flags & FlagFog) && !debugView && reach >= 0.5 && (eyePosition.w > 0.0 || fogLightDensity > 0.0);
}

float4 ReflectedAir(RayDesc ray, float reach, bool transmissionOnly = false)
{
    float4 air = float4(0,0,0,1);
    if (!HasSegmentFog(reach)) return air;
    float span = min(reach, 96.0);
    uint steps = budgetPressure < 0.35 && span > 18.0 ? 2u : 1u;
    float ds = span / float(steps);
    float3 sunlight = sunIntensity > 0.0 ? sunColor * (sunIntensity * FogSunPhase(dot(ray.Direction,sunDirection))) : 0.0;
    [loop]
    for (uint j = 0; j < steps; ++j)
    {
        float3 p = ray.Origin + (float(j) + 0.5) * ds * ray.Direction;
        float2 weights = AirWeights(p,ds);
        float opacity = weights.x;
        // Reconnecting an endpoint only needs extinction. Scattering is
        // sampled on the original path, including its light visibility rays.
        if (transmissionOnly)
        {
            air.a *= 1.0-opacity;
            continue;
        }
        float3 sun = 0.0, lamp = 0.0;
        CountEvent(46);
        float4 incident;
        bool cached = ReflectedFogSample(p,ray.Direction,incident);
        if (cached) CountEvent(47);
        if (sunIntensity > 0.0)
        {
            float visibility = cached ? incident.a : 0.5;
            if (!cached && budgetPressure < 0.6 && opacity > 0.015)
                visibility = TraceShadowAny(p,sunDirection,min(maxRayDistance,120.0)) ? 0.0 : 1.0;
            if (visibility > 0.0) sun = sunlight * (visibility * FogSunTransmission(p) * CloudShadowAt(p));
        }
        if (cached) lamp = incident.rgb;
        else if (budgetPressure < 0.6 && opacity > 0.015 && lightCount)
        {
            uint unused = 0u;
            lamp = FogLamp(p,unused,false);
        }
        // Never amplify the half-visible fallback outside the old volume.
        float3 light = ambientColor * ambientScale + sun + lamp;
        float3 extra = (cached || (budgetPressure < 0.6 && opacity > 0.015)) ?
            BeamScatter(lamp,sun,weights.y) : 0.0;
        air.rgb += air.a * (opacity * LimitRadiance(light, 4.0) + extra);
        air.a *= 1.0 - opacity;
    }
    return air;
}

float4 TraceStorefrontPixel(float2 samplePosition, uint2 texel, out float remoteDepth)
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
    const float3 towardNear = UnprojectRelative(samplePosition, 0.0, valid);
    if (!valid) return 0.0;

    const float3 eye = EyePosition();
    RayDesc viewRay;
    viewRay.Origin = eye;
    viewRay.TMin = length(towardNear);
    if (viewRay.TMin <= 1e-5) return 0.0;
    viewRay.Direction = towardNear / viewRay.TMin;
    viewRay.TMax = storefrontRange;

    const float depth = depthTex[int2(samplePosition)];
    if (depth > 0.0 && depth < 0.99999)
    {
        const float3 opaque = UnprojectRelative(samplePosition, depth, valid);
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
        const float remote=glassHitDistance[texel];
        const float4 prev=mul(relativeWorldToPreviousClip,float4(relativePos+viewRay.Direction*remote,1.0));
        const float4 pane=mul(relativeWorldToPreviousClip,float4(relativePos,1.0));
        if (remote>0.0 && prev.w>0.01 && pane.w>0.01)
        {
            const float2 oldPixel = (prev.xy / prev.w * float2(0.5,-0.5) + 0.5) * float2(renderSize);
            const float2 motion = oldPixel - (samplePosition - jitter);
            const float4 last = outputGlassReflection[texel];
            if (dot(motion, motion) < 0.25 && abs(last.w - pane.w) < 0.08 && last.w > 0.0)
            {
                remoteDepth=remote;
                return float4(last.rgb, depthGlass);
            }
        }
    }
    const uint triangleIndex = instanceMeta.Load(receiver.CommittedInstanceID() * MetaStride) + receiver.CommittedPrimitiveIndex();
    const float3 normal = TriangleNormal(triangleIndex, receiver.CommittedObjectToWorld3x4(), viewRay.Direction);
    RayDesc reflected;
    reflected.Origin = eye + (relativePos + normal * 0.03);
    reflected.Direction = reflect(viewRay.Direction, normal);
    reflected.TMin = 0.03;
    reflected.TMax = maxRayDistance;

    HitInfo hit;
    CountEvent(10);
    const bool solid = TraceMaterial(reflected, RAY_FLAG_CULL_BACK_FACING_TRIANGLES, false, hit, true);
    float3 light = 0.0;
    float confidence = 0.0;
    if (solid)
    {
        const float3 hitPos = reflected.Origin + reflected.Direction * hit.t + hit.paneOffset;
        light = ShadeHit(hit, hitPos, eye, -reflected.Direction, glassRoughness * glassRoughness * hit.t * 0.06, true, confidence, 1.0, true);
        light = InspectHit(hit, light);
    }
    float emissionDistance;
    uint dynamicEmission;
    const float4 emission = ReflectionEmission(reflected, solid ? hit.t : reflected.TMax, emissionDistance, dynamicEmission, EmitterCoverOwner(hit),8u);
    if (debugView == 7u) return float4(emission.rgb, depthGlass);
    if (!debugView)
        light = CompositeThroughPanes(reflected,solid ? hit.t : reflected.TMax,8u,
            light,emission,emissionDistance,dynamicEmission,confidence);
    if (!solid && emissionDistance < 0.0) return 0.0;
    float4 air = ReflectedAir(reflected, emissionDistance > 0.0 ? emissionDistance : hit.t);
    light = light * air.a + air.rgb;
    if (solid && !hit.dynamic && !dynamicEmission && emissionDistance<0.0) remoteDepth=hit.t;
    return float4(light / (1.0 + 0.5 * RadiancePeak(light)), depthGlass);
}

[numthreads(8, 8, 1)]
void TraceGlass(uint3 id : SV_DispatchThreadID)
{
    const uint2 size = max(renderSize / 2u, uint2(1u, 1u));
    if (any(id.xy >= size)) return;
    if (all(id.xy == 0u))
    {
        // Pack the producing scene frame into integers that are exact in the shared FP16 texture.
        outputGlassReflection[id.xy] = float4(frame & 2047u, (frame >> 11) & 2047u, frame >> 22, -1.0);
        return;
    }
    const float2 samplePosition = (float2(id.xy) + 0.5) * float2(renderSize) / float2(size);
    float remoteDepth;
    outputGlassReflection[id.xy] = TraceStorefrontPixel(samplePosition,id.xy,remoteDepth);
    glassHitDistance[id.xy]=remoteDepth;
}

bool IsSsrSkipped(uint2 coord)
{
    if ((flags & FlagHasSsrMask) == 0u)
        return false;
    uint ssrW, ssrH;
    ssrTrace.GetDimensions(ssrW, ssrH);
    if (ssrW == 0u || ssrH == 0u)
        return false;
    const int2 maxP = int2(min(uint2(ssrW, ssrH), max(renderSize / 2u, 1u))) - 1;
    const int2 p = min(int2(coord >> 1), maxP);
    // Raw SSRTrace_PS alpha: -1 = no surface, 0 = miss, 0..1 = SSR hit confidence.
    // Skip DXR only where SSR has a solid hit (>= 0.85) both here and across the 4 half-res
    // cardinal neighbours (~2 full-res px margin) so SSR/DXR boundaries and small camera motion
    // stay seamless without 1-frame holes.
    if (ssrTrace[p].a < 0.85)
        return false;
    const float minNeighbor = min(
        min(ssrTrace[max(p - int2(1, 0), int2(0, 0))].a, ssrTrace[min(p + int2(1, 0), maxP)].a),
        min(ssrTrace[max(p - int2(0, 1), int2(0, 0))].a, ssrTrace[min(p + int2(0, 1), maxP)].a));
    return minNeighbor >= 0.85;
}

[numthreads(64, 1, 1)]
void ResetTiles(uint index : SV_GroupIndex)
{
    if (index < LENS_START) workList[index] = 0;
    if (debugView == 7u && (flags & FlagProfile))
        for (uint j = 0u; j < LENS_WORDS; ++j)
            workList[LENS_START + index + j * 64u] = 0u;
}

// Age and SSR coverage follow the compact list, indexed by screen tile.
uint AgeAddress(uint2 tile)
{
    const uint2 grid = (renderSize + 7u) / 8u;
    return WORK_LIST_HEADER + grid.x * grid.y + tile.y * grid.x + tile.x;
}

groupshared uint occupied;
groupshared float ssrTile[36];
groupshared uint ssrBits[2];

uint SsrAddress(uint2 tile)
{
    uint2 grid = (renderSize + 7u) / 8u;
    return WORK_LIST_HEADER + 2u * (grid.x * grid.y + tile.y * grid.x + tile.x);
}

bool SharedSsrSkip(uint2 p)
{
    // One 4x4 half-resolution tile with a one-texel guard band.
    uint2 q = (p & 7u) >> 1u;
    int k = 7 + int(q.x + 6u*q.y);
    float center = ssrTile[k];
    if (center < 0.85) return false;
    float rim = min(min(ssrTile[k-1],ssrTile[k+1]),min(ssrTile[k-6],ssrTile[k+6]));
    if (rim >= 0.85) return true;
    // Keep the conservative footprint for car paint and silhouette edges.
    // The four samples contributing to this pixel must all be above the
    // zero-DXR threshold in SSR.fx, including the diagonal.
    if (center < 0.97 || rim < 0.65 || !(flags & FlagHistoryValid)) return false;
    int dx = (p.x & 1u) ? 1 : -1;
    int dy = (p.y & 1u) ? 6 : -6;
    if (min(ssrTile[k+dx+dy],min(ssrTile[k+dx],ssrTile[k+dy])) < 0.92) return false;
    if ((uint(materialId[p]*255.0+0.5) & 7u) == 2u || reflectionGuide[p].w < 0.0) return false;
    CountEvent(55);
    return true;
}

[numthreads(8, 8, 1)]
void Classify(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex, uint3 group : SV_GroupID)
{
    // Keep the frame stamp tile even with zero receivers.
    if (lane == 0) occupied = all(group.xy == 0u) ? 1u : 0u;
    bool sharedMask = (flags & FlagHasSsrMask) && !(qualityFlags & 256u);
    if (sharedMask)
    {
        if (lane < 2u) ssrBits[lane] = 0u;
        if (lane < 36u)
        {
            uint w,h;
            ssrTrace.GetDimensions(w,h);
            int2 hi = int2(min(uint2(w,h),max(renderSize/2u,1u)))-1;
            int2 tap = int2(group.xy*4u + uint2(lane%6u,lane/6u))-1;
            ssrTile[lane] = all(hi >= 0) ? ssrTrace[clamp(tap,0,hi)].a : 0.0;
        }
    }
    GroupMemoryBarrierWithGroupSync();
    const uint2 p = id.xy;
    const bool inside = all(p < renderSize);
    uint tileFlags = 0u, coverageBit = 0u;
    if (inside)
    {
        // The previous guide is still intact until Trace. A moving reflected object
        // invalidates the entire tile even when its receiver stayed still.
        if ((flags & FlagHistoryValid) && ((flags & FlagAdaptive) || budgetPressure > 0.0) && reflectionGuide[p].w < 0.0)
            tileFlags |= 2u;
        const float z = depthTex[p];
        const float4 s = gbufferSpecular[p];
        // Wet receivers can flip their normal. Keep both orientations conservatively.
        if (z > 0.0 && z < 0.99999 && min(s.r, s.b) >= 0.5 / 255.0 &&
            (s.g > glossCutoff || (wetness > 0.0 && s.g > 0.20)))
        {
            CountEvent(9);
            bool skip = false;
            if (sharedMask) skip = SharedSsrSkip(p);
            else skip = IsSsrSkipped(p);
            if (!skip)
            {
                uint mask = 1u;
                if ((flags & FlagAdaptive) && (flags & FlagHistoryValid) && !(qualityFlags & 512u))
                {
                    float4 old = reflectionGuide[p];
                    // Protect entire tiles around sharp surfaces, sky edges,
                    // missing guides and short contacts.
                    if (old.z < 1.5 || frac(abs(old.w)) < 0.26 || s.g > 0.75) mask |= 4u;
                }
                tileFlags |= mask;
            }
            else
            {
                coverageBit = 1u << (lane & 31u);
                CountEvent(1);
            }
        }
    }
    uint waveFlags = WaveActiveBitOr(tileFlags);
    if (WaveIsFirstLane() && waveFlags) InterlockedOr(occupied,waveFlags);
    if (sharedMask)
    {
        uint2 bits = WaveActiveBitOr(lane < 32u ? uint2(coverageBit,0) : uint2(0,coverageBit));
        if (WaveIsFirstLane())
        {
            if (bits.x) InterlockedOr(ssrBits[0],bits.x);
            if (bits.y) InterlockedOr(ssrBits[1],bits.y);
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (lane == 0 && ((flags & FlagAdaptive) || budgetPressure > 0.0))
    {
        const uint address = AgeAddress(group.xy);
        const uint old = (flags & FlagHistoryValid) ? workList[address] : 0u;
        const uint age = (old >> 8u) == ((frame - 1u) & 0x00ffffffu) ? old & 127u : 0u;
        uint nextAge = (occupied & 3u) == 1u ? min(127u,age+1u) : 0u;
        uint coarse = occupied == 1u && nextAge >= 6u && (flags & FlagAdaptive) &&
            !(qualityFlags & 512u) ? 128u : 0u;
        workList[address] = (frame << 8u) | nextAge | coarse;
    }
    if (occupied & 1u)
    {
        if (sharedMask && lane < 2u) workList[SsrAddress(group.xy)+lane] = ssrBits[lane];
        if (lane == 0)
        {
            uint offset;
            InterlockedAdd(workList[0], 1u, offset);
            workList[WORK_LIST_HEADER + offset] = group.x | (group.y << 16);
        }
    }
    else if (inside)
    {
        // Neighbours still sample these borders. Clear only the destination history.
        outputReflection[p] = 0.0;
        reflectionMotion[p] = 0.0;
        reflectionGuide[p] = 0.0;
        if (parity == 0u)
        {
            reflectionHistoryB[p] = 0.0;
            reflectionGeometryB[p] = 0.0;
        }
        else
        {
            reflectionHistoryA[p] = 0.0;
            reflectionGeometryA[p] = 0.0;
        }
    }
}

[numthreads(1, 1, 1)]
void TileArgs()
{
    const uint count = workList[0];
    dispatchArgs[0] = min(count, 256u);
    dispatchArgs[1] = (count + 255u) / 256u;
    dispatchArgs[2] = 1u;
    const uint wet = workList[WATER_TILE_COUNT];
    dispatchArgs[3] = min(wet, 256u);
    dispatchArgs[4] = (wet + 255u) / 256u;
    dispatchArgs[5] = 1u;
}

bool RemapTile(inout uint3 id)
{
    if ((flags & FlagTiles) == 0u) return true;
    const uint index = (id.y >> 3) * 256u + (id.x >> 3);
    if (index >= workList[0]) return false;
    const uint tile = workList[WORK_LIST_HEADER + index];
    id.xy = uint2(tile & 65535u, tile >> 16) * 8u + (id.xy & 7u);
    return true;
}

// Only borrow a probe sample after an independent world ray established the
// receiver and the remote depth. A five-frame refresh cycle cannot lock
// to the checkerboard, 2x2 or 4x4 sample rotation.
bool TryEnvironment(uint2 pixel, float3 relativePos, float3 normal, float rough, RayDesc ray,
    out float remote, out float3 color, out bool checkForeground)
{
    remote = -1.0;
    color = 0.0;
    checkForeground = false;
    if (environmentOrigin.w <= 0.0 || !(flags & FlagHistoryValid) || (debugView && debugView != 6u) ||
        ray.Direction.z < 0.28 || dot(relativePos, relativePos) > 40.0 * 40.0 ||
        (Hash(pixel.x + pixel.y * renderSize.x) + frame) % 5u == 0u) return false;
    const bool vehicle = (uint(materialId[pixel] * 255.0 + 0.5) & 7u) == 2u;
    if (!vehicle && rough < 0.22) return false;
    if (vehicle) CountEvent(33);
    if ((flags & FlagTiles) && ((flags & FlagAdaptive) || budgetPressure > 0.0) &&
        (workList[AgeAddress(pixel >> 3u)] & 127u) < 3u) return false;
    const float3 travel = EyePosition() - environmentOrigin.xyz;
    if (dot(travel, travel) > 1.0) return false;
    const float4 prev = mul(relativeWorldToPreviousClip, float4(relativePos, 1.0));
    if (prev.w <= 0.01) return false;
    const float2 at = (prev.xy / prev.w * float2(0.5,-0.5) + 0.5) * float2(renderSize) + previousJitter;
    const float2 motion = at - (float2(pixel) + 0.5);
    if (dot(motion,motion) > 4.0 || any(at < 0.0) || any(at >= float2(renderSize))) return false;
    if (vehicle)
    {
        // A stationary camera does not imply stationary paint. Reject object
        // motion relative to the camera projection, including disocclusions.
        const float2 velocity = receiverMotion[pixel];
        const float2 drift = velocity * float2(renderSize) + previousJitter - jitter - motion;
        if (!all(isfinite(drift)) || dot(drift, drift) > 0.25 || receiverReactive[pixel] > 0.1) return false;
    }
    const int2 tap = int2(at);
    const float4 old = parity == 0u ? reflectionGeometryA[tap] : reflectionGeometryB[tap];
    if (old.z <= 0.0 || abs(old.z - prev.w) > max(0.05, 0.01 * prev.w) || dot(UnpackOctNormal(old.xy), normal) < (vehicle ? 0.9995 : 0.995)) return false;

    const bool sky = old.w == -1.0;
    // A sharp coat magnifies small errors in a low-resolution facade.
    // Sky reuse only validates a miss and keeps the native sky unchanged.
    if (vehicle && !sky && rough < 0.10) return false;
    if (sky ? (ray.Direction.z < 0.45 || ray.TMax < 70.0) : (old.w < 35.0 || old.w >= ray.TMax)) return false;
    // Project the previous world hit from the map's own centre. The difference
    // from the uncorrected direction bounds the parallax error at occlusion edges.
    const float3 offset = ray.Origin - environmentOrigin.xyz;
    const float3 dir = sky ? ray.Direction : normalize(offset + ray.Direction * old.w);
    if (dir.z < 0.18 || dot(dir, ray.Direction) < 0.985) return false;
    const float2 uv = 0.5 + float2(dot(dir.xy, environmentBasis.xy), dot(dir.xy, environmentBasis.zw)) *
        (0.5 / (1.0 + dir.z));
    uint width, height;
    environmentMap.GetDimensions(width, height);
    const float2 p = uv * float2(width,height) - 0.5;
    const int2 base = int2(floor(p));
    if (any(base < 0) || any(base + 1 >= int2(width,height))) return false;
    const float4 a = environmentMap[base], b = environmentMap[base + int2(1,0)];
    const float4 c = environmentMap[base + int2(0,1)], d = environmentMap[base + int2(1,1)];
    const float4 depths = float4(a.w,b.w,c.w,d.w);
    if (sky)
    {
        if (!all(depths == -1.0)) return false;
    }
    else
    {
        const float2 f = frac(p);
        const float4 sampleValue = lerp(lerp(a,b,f.x), lerp(c,d,f.x), f.y);
        if (!all(isfinite(sampleValue)) || sampleValue.w < 30.0 ||
            any(abs(depths - sampleValue.w) > 0.04 * sampleValue.w)) return false;
        const float3 hit = dir * sampleValue.w - offset;
        remote = dot(hit, ray.Direction);
        const float3 error = hit - ray.Direction * remote;
        if (remote >= ray.TMax || abs(remote - old.w) > old.w * 0.035 || dot(error,error) > (vehicle ? 0.04 : 0.16)) return false;
        const float4 last = parity == 0u ? reflectionHistoryA[tap] : reflectionHistoryB[tap];
        const float peak = RadiancePeak(last.rgb);
        // Keep the native HDR colour only where it agrees with the traced
        // lighting. Never bake a second fog or specular response into it.
        if (!all(isfinite(last)) || last.a < 0.96 || RadiancePeak(abs(sampleValue.rgb - last.rgb)) > (vehicle ? 0.012 + 0.15 * peak : 0.025 + 0.28 * peak)) return false;
        // Ease small exposure differences without shifting the hue. Leave
        // black texels black and let the next full ray reset the reference.
        const float gain = clamp((peak + 0.02) / (RadiancePeak(sampleValue.rgb) + 0.02), 0.85, 1.15);
        color = max(0.0, sampleValue.rgb) * lerp(1.0, gain, 0.5);
    }
    // Always trace the foreground on a vehicle, even if its own mesh
    // fell out of the traffic grid. Keep the full segment for emission.
    if (vehicle)
    {
        checkForeground = true;
        if (sky) CountEvent(34);
        else CountEvent(35);
        return true;
    }
    // A nearby dynamic obstruction still needs a real visibility and material
    // query. The height grid is relative to the current eye, not the probe.
    [unroll]
    for (uint j = 0; j < 5; ++j)
    {
        const float3 pointOnRay = ray.Origin + (float(j) * 3.0) * ray.Direction;
        const int2 cell = int2(floor((pointOnRay.xy - EyePosition().xy) * 0.25 + 16.0));
        int2 bounded = clamp(cell,0,31);
        checkForeground = checkForeground || any(cell != bounded);
        const float top = trafficHeights[bounded.y * 8 + bounded.x / 4][bounded.x & 3];
        checkForeground = checkForeground || top >= pointOnRay.z - 1.5;
    }
    return true;
}

// Receiver roughness is in [0.04, 0.95]. Negative values denote motion.
// Reserve the next negative interval for emission without rigid motion so
// reconstructed samples carry the same history rejection as their sources.
float PackGuideRoughness(float rough, bool moving, bool animated)
{
    return animated ? -1.0 - rough : moving ? -rough : rough;
}

float GuideRoughness(float w)
{
    return frac(abs(w));
}

float3 PaneSky(float3 dir)
{
    float3 fallback = SkyRadiance(dir);
    float3 sky;
    if (dir.z < 0.12 || !EnvironmentSky(dir,sky)) return fallback;
    return lerp(fallback,sky,smoothstep(0.12,0.28,dir.z));
}

// One specular bounce at a nearby windscreen or side window. Stop at
// opaque geometry or sky, without recursively reflecting more panes.
float3 VehiclePaneRadiance(RayDesc incident, VehiclePane pane, float3 eye)
{
    RayDesc bounce;
    float3 pos = incident.Origin + pane.t * incident.Direction;
    float bias = OriginBias(pos,pane.t);
    bounce.Origin = pos + bias*pane.normal;
    bounce.Direction = reflect(incident.Direction, pane.normal);
    bounce.TMin = 0.5*bias;
    bounce.TMax = min(incident.TMax, 40.0);
    HitInfo hit;
    bool solid = TraceMaterial(bounce, RAY_FLAG_NONE, true, hit);
    float3 transmission = 1.0;
    if (!(qualityFlags & 32768u) && budgetPressure < 0.35)
        transmission = PaneTransmission(bounce,solid ? hit.t : bounce.TMax);
    if (!solid) return transmission*PaneSky(bounce.Direction);
    float confidence;
    return transmission * ShadeHit(hit, bounce.Origin + hit.t * bounce.Direction, eye, -bounce.Direction,
                    0.002, false, confidence, 1.0, true);
}

#include "dxrlayers.hlsli"

// Exact polygon coverage in a short segment around the visible receiver.
// The inset is excluded from all world masks, including its own bounce.
bool ProbeInset(uint2 pixel, float3 direction, float reach, out RayDesc ray,
    out float3 contact, out float3 normal, out float3 oldCentre, out float3 oldNormal, out uint owner, out bool tracked)
{
    ray = (RayDesc)0;
    contact = normal = oldCentre = oldNormal = 0.0;
    owner = 0u;
    tracked = false;
    uint2 tile = min(uint2(63,35),pixel*uint2(64,36)/renderSize);
    if (!(reflectorTiles[tile.y>>1u][(tile.y&1u)*2u+(tile.x>>5u)] & (1u<<(tile.x&31u)))) return false;
    RayDesc probe;
    probe.Origin = EyePosition();
    probe.Direction = direction;
    probe.TMin = max(nearClip,reach-0.045);
    probe.TMax = reach+0.006;
    if (!(reach > nearClip) || !isfinite(reach) || !all(isfinite(direction)) || probe.TMin >= probe.TMax) return false;
    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    q.TraceRayInline(scene,RAY_FLAG_NONE,0x40u,probe);
    while (q.Proceed()) {}
    if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT) return false;
    normal = normalize(mul((float3x3)q.CommittedObjectToWorld3x4(),float3(0,0,1)));
    if (dot(normal,direction) >= 0.0) return false;
    contact = probe.Origin + direction*q.CommittedRayT();
    uint address = q.CommittedInstanceID()*MetaStride;
    uint2 stamp = instanceMeta.Load2(address+MetaMotionFrame);
    owner = instanceMeta.Load(address+MetaHistoryOwner);
    tracked = stamp.x == frame && (stamp.y & 1u);
    oldCentre = contact;
    oldNormal = normal;
    if (tracked)
    {
        float4 a = asfloat(instanceMeta.Load4(address+MetaPrevious));
        float4 b = asfloat(instanceMeta.Load4(address+MetaPrevious+16u));
        float4 c = asfloat(instanceMeta.Load4(address+MetaPrevious+32u));
        // The optical axis can differ from the physical plane normal.
        // Reproject the same point on the moving outline in that case.
        float2 xy = mul(q.CommittedWorldToObject3x4(),float4(contact,1.0)).xy;
        oldCentre = float3(a.w,b.w,c.w) + xy.x*float3(a.x,b.x,c.x) + xy.y*float3(a.y,b.y,c.y);
        oldNormal = normalize(float3(a.z,b.z,c.z));
    }
    else if (!owner)
    {
        // Static placements have no transform history. Their current plane
        // is valid in both frames, even when the camera moves.
        tracked = true;
        owner = Hash(q.CommittedInstanceID()+1u);
    }
    float bias = OriginBias(contact,reach);
    ray.Origin = contact + normal*bias;
    ray.Direction = reflect(direction,normal);
    ray.TMin = 0.5*bias;
    uint optics = instanceMeta.Load(address+MetaMeshSlot);
    if ((optics >> 24u) == 0xd1u)
    {
        // Expand the field about the inset centre without changing coverage.
        float scale = clamp(float(optics & 65535u) / 1024.0,1.0,4.0);
        float3 centre = mul(q.CommittedObjectToWorld3x4(),float4(0,0,0,1));
        float3 widened = direction*q.CommittedRayT() + (scale-1.0)*(contact-centre);
        if (scale > 1.0 && dot(widened,normal) < -1e-5)
        {
            ray.Direction = reflect(normalize(widened),normal);
            // Use the effective local normal for the virtual image history.
            float3 adjusted = normalize(ray.Direction-direction);
            oldNormal = normalize(oldNormal + (adjusted-normal));
            normal = adjusted;
        }
        ray.TMin = max(ray.TMin,float((optics>>16u)&255u)*0.001);
    }
    ray.TMax = max(1.0,maxRayDistance);
    return true;
}

#include "dxrmedia.hlsli"

bool OpticalPrimary(uint2 pixel, float3 direction, inout float reach, out float3 radiance, out LayerGuide guide)
{
    guide = (LayerGuide)0;
    radiance = 0.0;
    float3 contact, normal, oldCentre, oldNormal;
    uint owner;
    bool tracked;
    RayDesc ray;
    bool mirror = ProbeInset(pixel,direction,reach,ray,contact,normal,oldCentre,oldNormal,owner,tracked);
    float3 through = 1.0, specular = 0.0;
    [branch] if ((passOptions.w & 4u) && reach > nearClip && all(isfinite(direction)) && dot(direction,direction)>0.5)
    {
        RayDesc camera;
        camera.Origin = EyePosition();
        camera.Direction = direction;
        camera.TMin = nearClip;
        camera.TMax = mirror ? min(reach,length(contact-camera.Origin)) : reach;
        float first;
        float3 transmission, fresnel;
        if (RefractMedia(camera,true,first,transmission,fresnel))
        {
            ray = camera;
            reach = first;
            through = transmission;
            specular = fresnel;
            mirror = false;
        }
        else if (!mirror) return false;
        else
        {
            RayDesc reflectedRay = ray;
            if (RefractMedia(reflectedRay,false,first,transmission,fresnel))
            {
                ray = reflectedRay;
                through = transmission;
                specular = fresnel;
                // A refracted path no longer has a single virtual plane.
                mirror = false;
            }
        }
    }
    else if (!mirror) return false;
    HitInfo hit;
#ifdef DXR_RASTER
    bool refineMirror = mirror && (rasterCounts[GeometryHeader]&2u);
    bool found = TraceMaterial(ray,RAY_FLAG_NONE,false,hit,false,refineMirror ? CameraMask : WorldMask);
    if (found && mirror && rasterCounts[GeometryHeader] && WaveIsFirstLane()) ReportGeometry(hit.meshKey,1u);
#else
    bool found = TraceMaterial(ray,RAY_FLAG_NONE,false,hit);
#endif
    float distanceHit = found ? hit.t : ray.TMax;
    float3 background;
    if (found) background = RebuiltLight(hit,ray.Origin+hit.t*ray.Direction,-ray.Direction,SurfaceLightOptions(true));
    else background = SkyRadiance(ray.Direction);
    float source;
    uint tag;
    uint mask = 8u | StorefrontMask;
    float4 emission = ReflectionEmission(ray,distanceHit,source,tag,EmitterCoverOwner(hit),mask);
    radiance = CompositeThroughPanes(ray,distanceHit,mask,background,emission,source,tag,0.0);
    radiance = specular+through*radiance;
    if (mirror && found && all(isfinite(oldNormal)))
        radiance = ResolveSpecularLayer(pixel,Hash(owner^0xa3f12u),hit,ray.Origin+hit.t*ray.Direction,
            contact,normal,oldCentre,oldNormal,tracked && !tag && source < 0.0,radiance,guide);
    return all(isfinite(radiance));
}

struct ReflectionJob
{
    uint2 pixel;
    RayDesc ray;
    SurfaceHit surfaceHit;
    float3 shading, mapped;
    float viewDepth, rough, remote;
    uint options;
};

// Keep the traced endpoint and receiver together across the lane reorder.
// Adaptive sampling runs in original screen order.
void GatherReflection(uint3 id, out ReflectionJob job)
{
    job = (ReflectionJob)0;
    if (!RemapTile(id)) return;
    if (any(id.xy >= renderSize)) return;
    reflectionMotion[id.xy] = 0.0;
    if (passOptions.x) mirrorLayer[id.xy] = 0;
    bool ssr = false;
    if ((flags & FlagTiles) && (flags & FlagHasSsrMask) && !(qualityFlags & 256u))
    {
        uint lane = (id.y & 7u)*8u + (id.x & 7u);
        ssr = (workList[SsrAddress(id.xy >> 3u)+(lane >> 5u)] & (1u << (lane & 31u))) != 0u;
    }
    else ssr = IsSsrSkipped(id.xy);
    if ((flags & FlagProfile) && !(flags & FlagTiles))
    {
        const float z = depthTex[id.xy];
        const float4 s = gbufferSpecular[id.xy];
        if (z > 0.0 && z < 0.99999 && min(s.r, s.b) >= 0.5 / 255.0 &&
            (s.g > glossCutoff || (wetness > 0.0 && s.g > 0.20)))
        {
            CountEvent(9);
            if (ssr) CountEvent(1);
        }
    }
    if (ssr)
    {
        outputReflection[id.xy] = 0.0;
        reflectionGuide[id.xy] = 0.0;
        return;
    }
    const int2 pixel = int2(id.xy);

    bool valid;
    const float3 relativePos = RelativeWorldAt(pixel, valid);
    if (!valid)
    {
        outputReflection[id.xy] = 0.0;
        reflectionGuide[id.xy] = 0.0;
        return;
    }

    const float viewDepth = dot(worldToClip[3].xyz, relativePos);
    if (viewDepth <= 0.01 || viewDepth > 65000.0)
    {
        outputReflection[id.xy] = 0.0;
        reflectionGuide[id.xy] = 0.0;
        return;
    }

    const float3 eye = EyePosition();
    const float dist = length(relativePos);
    const float3 forward = dist > 1e-5 ? relativePos / dist : float3(0.0, 1.0, 0.0);

    float3 normal = DecodeGBufferNormal(gbufferNormal[pixel]);
    if (dot(normal, forward) > 0.0)
        normal = -normal;

    bool reflective;
    const float4 material = gbufferSpecular[pixel];
    const float rough = ReceiverRoughness(material, normal, reflective);

    if (!reflective)
    {
        outputReflection[id.xy] = 0.0;
        reflectionGuide[id.xy] = 0.0;
        return;
    }

    bool followEmitter = false;
    int skip = IsCheckerSkipped(id.xy, rough) ? 1 : (IsRoughSkipped(id.xy, rough) ? 2 : 0);
    if ((flags & FlagAdaptive) != 0u || budgetPressure > 0.0)
    {
        // Reproject the receiver before thinning. Trace newly uncovered geometry at full rate.
        const float4 prev = mul(relativeWorldToPreviousClip, float4(relativePos, 1.0));
        const float2 uv = prev.xy / max(prev.w, 0.01) * float2(0.5, -0.5) + 0.5;
        const float2 previousPixel = uv * float2(renderSize) + previousJitter;
        const int2 tap = int2(floor(previousPixel));
        bool stable = false;
        float variance = 1.0;
        bool contact = false;
        const float speed = length(previousPixel - float2(pixel) - 0.5);
        // Keep geometry for moving emitters, but skip colour history when
        // motion, gloss or a newly active tile already requires a fresh ray.
        bool needsVariance = rough >= 0.10 && speed <= 8.0;
        uint tileRate = 0u;
        if (flags & FlagTiles)
        {
            tileRate = workList[AgeAddress(id.xy >> 3u)] & 255u;
            needsVariance = needsVariance && (tileRate & 127u) >= 3u;
        }
        if ((flags & FlagHistoryValid) && prev.w > 0.01 && all(tap >= 0) && all(tap < int2(renderSize)))
        {
            const float4 old = parity == 0u ? reflectionGeometryA[tap] : reflectionGeometryB[tap];
            const bool sameSurface = abs(old.z - prev.w) < max(0.08, prev.w * 0.02) && dot(normal, UnpackOctNormal(old.xy)) > 0.94;
            followEmitter = sameSurface && old.w <= TransientEmission;
            contact = !(qualityFlags & 4u) && sameSurface && old.w > 0.0 && old.w < 1.2 && rough < 0.42;
            stable = sameSurface && !followEmitter && needsVariance;
            [branch] if (stable)
            {
                const int2 side = min(tap + int2(1,0), int2(renderSize) - 1);
                const float4 a = parity == 0u ? reflectionHistoryA[tap] : reflectionHistoryB[tap];
                const float4 b = parity == 0u ? reflectionHistoryA[side] : reflectionHistoryB[side];
                variance = RadiancePeak(abs(a.rgb - b.rgb)) / (0.05 + RadiancePeak(a.rgb));
                if (a.a > 0.08 && a.a < 0.9) stable = false;
            }
        }
        const float strength = max(budgetPressure, (flags & FlagAdaptive) ? 0.5 : 0.0);
        const float contribution = min(material.r, material.b) * (1.0 - rough);
        const bool urgent = !stable || variance > 0.45;
        if (urgent)
        {
            if (followEmitter || (flags & FlagAdaptive)) skip = 0;
        }
        else if (rough >= max(0.46 - 0.16 * strength, fullRoughness) && viewDepth > 70.0 - 45.0 * strength &&
                 contribution < 0.55 && speed < 3.0 && variance < 0.2)
            skip = any(id.xy & 3u) ? 4 : 0;
        else if (viewDepth > 25.0 && contribution < strength * 0.45 && rough > 0.18 && !IsAnchor(id.xy))
            skip = 2;

        if (flags & FlagAdaptive)
        {
            // Reserve anchors and disocclusions. Redistribute the remaining fine rays
            // within this wave without increasing the number chosen by the coarse policy.
            const bool eligible = !urgent && !IsAnchor(id.xy);
            const uint budget = WaveActiveCountBits(eligible && skip == 0);
            const uint candidates = WaveActiveCountBits(eligible);
            // An empty or full budget leaves the original mask unchanged.
            if (budget && budget < candidates)
            {
                const float need = max(variance * 2.0, max(speed * 0.1, contribution));
                const bool important = eligible && (contact || need > 0.3);
                const uint high = WaveActiveCountBits(important);
                const uint low = candidates - high;
                const uint highRank = WavePrefixCountBits(important);
                const uint lowRank = WavePrefixCountBits(eligible && !important);
                const uint groupSize = important ? high : low;
                const uint rank = (important ? 0u : high) +
                    ((important ? highRank : lowRank) + frame) % max(groupSize,1u);
                if (eligible) skip = rank < budget ? 0 : (skip == 0 ? 2 : skip);
            }
        }
        // Leave the 4x4 lattice and a rotating refresh intact. Reject
        // changes per pixel even on tiles classified as calm last frame.
        bool refresh = ((id.x & 3u) | ((id.y & 3u) << 2u)) == (frame & 15u);
        if ((tileRate & 128u) && stable && !contact && variance < 0.075 && speed < 1.25 &&
            viewDepth > 18.0 && rough > 0.34 && contribution < 0.28 && budgetPressure > 0.0 &&
            !refresh && any(id.xy & 3u) && skip != 4 && (uint(materialId[pixel]*255.0+0.5) & 7u) != 2u)
        {
            if (!skip) CountEvent(56);
            skip = 4;
        }
        // Rotate a fine sample through the sparse lattice while retaining the fixed anchor.
        if (skip == 4 && refresh) skip = 0;
    }
    else if (skip != 0 && (flags & FlagHistoryValid))
    {
        // Fixed checkerboard has no receiver reprojection. Give a known
        // lens a fresh sample instead of filling it from adjacent bodywork.
        const float4 old = parity == 0u ? reflectionGeometryA[id.xy] : reflectionGeometryB[id.xy];
        followEmitter = old.w < TransientEmission && abs(old.z - viewDepth) < max(0.08, viewDepth * 0.02) &&
            dot(normal, UnpackOctNormal(old.xy)) > 0.94;
        if (followEmitter) skip = 0;
    }
    // Use one deterministic centre sample on nearby mirror lobes. Retain
    // the adaptive checkerboard when the frame is already over budget.
    const bool paint = dist < 35.0 && (uint(materialId[pixel] * 255.0 + 0.5) & 7u) == 2u;
    const bool mirror = rough <= 0.055 || (paint && rough < 0.2);
    if (mirror && dist < 18.0 && budgetPressure < 0.5) skip = 0;
    if (!(qualityFlags & 536870912u) && paint && mirror && dist < 4.0) skip = 0;
    if (skip != 0)
    {
        reflectionMotion[id.xy] = float4(0, 0, 0, -float(skip));
        outputReflection[id.xy] = 0.0;
        reflectionGuide[id.xy] = 0.0;
        return;
    }

    float3 shading = normal;
    [branch] if (paint && mirror)
    {
        // Match the glass replay on smooth paint. A tiny change in the
        // encoded hood normal can move a reflected pane by several pixels.
        float3 sum = normal * 2.0;
        const int taps = !(qualityFlags & 536870912u) && dist < 12.0 ? 8 : 4;
        [loop] for (int k = 0; k < taps; ++k)
        {
            const int2 axis = k < 2 ? int2(1,0) : k < 4 ? int2(0,1) : k < 6 ? int2(1,1) : int2(1,-1);
            const int2 tap = clamp(pixel + axis * ((k & 1) ? -1 : 1), int2(0,0), int2(renderSize) - 1);
            if (taps == 8 && (uint(materialId[tap]*255.0+0.5) & 7u) != 2u) continue;
            const float3 n = DecodeGBufferNormal(gbufferNormal[tap]);
            const float d = dot(n,normal);
            sum += n * ((k < 4 ? 1.0 : 0.5) * sign(d) * smoothstep(0.9996,0.99995,abs(d)));
        }
        shading = normalize(sum);
    }
    else if (!mirror) shading = ReflectionNormal(pixel, normal);
    float3 reflDir = reflect(forward, shading);
    if (!mirror && (flags & FlagRoughRays) && rough > 0.06)
    {
        uint state = Hash(id.x + id.y * renderSize.x + frame * 0x9e3779b9u);
        const float angle = Random(state) * 6.2831853;
        // Match the vehicle mask in SSR.fx: category 2 is the car body.
        // Keep the base gloss for coverage and sampling density. Only the clear
        // top layer determines the reflected ray spread on glossy paint.
        const uint category = uint(materialId[pixel] * 255.0 + 0.5) & 7u;
        const float coat = category == 2u ? smoothstep(0.50, 0.60, gbufferSpecular[pixel].g) : 0.0;
        // Periodically sample the centre of the coat lobe to find narrow
        // lenses. Re-test that direction even when a lens was dark.
        const uint phase = (flags & FlagFastChecker) ? frame >> 1u : frame;
        const bool centre = followEmitter || ((id.x + 2u * id.y + phase) & 3u) == 0u;
        const float rayRoughness = lerp(rough, centre ? 0.0 : min(rough, 0.10), coat);
        const float radius = sqrt(Random(state)) * rayRoughness * rayRoughness * 0.35;
        const float3 tangent = normalize(cross(abs(reflDir.z) < 0.95 ? float3(0,0,1) : float3(0,1,0), reflDir));
        const float3 dir = normalize(reflDir + radius * (cos(angle) * tangent + sin(angle) * cross(reflDir, tangent)));
        if (dot(dir, shading) > 0.0) reflDir = dir;
    }
    if (dot(reflDir, shading) > 0.0)
    {
        RayDesc ray;
        const float bias = (qualityFlags & 4u) || !paint ? 0.06 : lerp(0.022,0.06,smoothstep(2.0,12.0,dist));
        ray.Origin = eye + (relativePos + (paint && mirror ? shading : normal) * max(bias, 0.003 * dist));
        ray.Direction = reflDir;
        ray.TMin = bias;
        const float savings = max(budgetPressure, (flags & FlagAdaptive) ? 0.45 : 0.0) *
            smoothstep(25.0, 85.0, dist) * smoothstep(0.18, 0.5, rough);
        ray.TMax = maxRayDistance * (1.0 - 0.65 * savings);
        float remote;
        float3 mapped;
        bool foreground;
        const bool hybrid = TryEnvironment(id.xy, relativePos, shading, rough, ray, remote, mapped, foreground);
        RayDesc primary = ray;
        if (hybrid)
        {
            CountEvent(27);
            if (foreground)
            {
                // Keep the original segment for emissive lenses, signs and glass.
                primary.TMax = min(primary.TMax, remote > 0.0 ? remote * 0.96 : 32.0);
                CountEvent(30);
            }
            else if (remote > 0.0) CountEvent(29);
            else CountEvent(28);
        }
        else CountEvent(31);
        job.pixel = id.xy;
        job.ray = ray;
        job.shading = shading;
        job.viewDepth = viewDepth;
        job.rough = rough;
        bool coarse = savings > 0.25;
        job.options = (paint ? 1u : 0u) | (mirror ? 2u : 0u) | (hybrid ? 4u : 0u) |
            (foreground ? 8u : 0u) | (coarse ? 16u : 0u);
        job.remote = remote;
        job.mapped = mapped;
        if (!hybrid || foreground)
        {
            CountEvent(2);
            float3x4 unused;
            SurfaceHit endpoint;
            if (IntersectMaterial(primary,RAY_FLAG_NONE,coarse,rough < 0.3,endpoint,unused)) job.options |= 32u;
            job.surfaceHit = endpoint;
        }
    }
    else
    {
        outputReflection[id.xy] = float4(0,0,0,viewDepth);
        reflectionGuide[id.xy] = float4(PackOctNormal(shading),-1.0,PackGuideRoughness(rough,false,false));
    }
}

void FinishReflection(ReflectionJob job)
{
    uint2 id = job.pixel;
    float3 shading = job.shading;
    float viewDepth = job.viewDepth;
    float rough = job.rough;
    float hitDist = -1.0;
    bool movingHit = false;
    uint dynamicEmission = 0u;
    float3 radiance = 0.0;

    {
        int2 pixel = int2(id);
        float3 eye = EyePosition();
        RayDesc ray = job.ray;
        float3 reflDir = ray.Direction;
        float remote = job.remote;
        float3 mapped = job.mapped;
        bool hybrid = (job.options & 4u) != 0u, foreground = (job.options & 8u) != 0u;
        bool paint = (job.options & 1u) != 0u, mirror = (job.options & 2u) != 0u;
        bool solid = (job.options & 32u) != 0u;
        HitInfo hit = (HitInfo)0;
        if (solid)
            solid = EvaluateSurface(ray,(job.options & 16u) != 0u,job.surfaceHit,InstanceTransform(job.surfaceHit.instanceId),hit);
        float confidence = 0.0;
        if (solid)
        {
            reflectionMotion[id.xy] = hit.motion;
            hitDist = hit.t;
            const float3 hitPos = ray.Origin + reflDir * hit.t + hit.paneOffset;
            // The road beside a sill can straddle the car shadow within one
            // 0.25 m cache cell. Keep a depth-validated screen sample, but
            // rebuild hidden road lighting locally instead of borrowing it.
            float screenCacheWeight = 1.0;
            if ((hit.family & 8388608u) && hit.t < 6.0 &&
                (uint(materialId[pixel] * 255.0 + 0.5) & 7u) == 2u)
                screenCacheWeight = smoothstep(3.0, 6.0, hit.t);
            radiance = ShadeHit(hit, hitPos, eye, -reflDir, rough * rough * 0.07 * 0.3, false, confidence, screenCacheWeight, true);
            movingHit = hit.dynamic;
            radiance = InspectHit(hit, radiance);
        }
        else if (hybrid && remote > 0.0)
        {
            hitDist = remote;
            radiance = mapped;
        }
        else
        {
            // Sky miss: leave hitDist = -1 so Filter encodes a signed sky-miss (-depth) and deferred_lighting
            // reveals the game's real REFLECTION_MAP_COLOUR (Physical Sky + Volumetric Clouds + sun/moon/stars).
            hitDist = -1.0;
            radiance = 0.0;
        }
        float emissionDistance;
        const float backgroundDistance = hitDist > 0.0 ? hitDist : ray.TMax;
        const float4 emission = ReflectionEmission(ray,backgroundDistance,emissionDistance,dynamicEmission,EmitterCoverOwner(hit),8u,true);
        if (debugView == 7u && (flags & FlagProfile) && dynamicEmission >= FirstControlTag && dynamicEmission < FirstBandTag)
        {
            const uint key = dynamicEmission - FirstControlTag;
            const float peak = RadiancePeak(emission.rgb);
            // Keep the brightest isolated sample and its render pixel together.
            // Quantize only the diagnostic value, in 1/8 stops from 2^-16.
            const uint level = uint(clamp(round(log2(max(peak, 1e-8)) * 8.0) + 128.0, 1.0, 255.0));
            if (peak > 0.0 && (key & 15u) < 15u && all(id.xy < 4096u))
                InterlockedMax(workList[LENS_START + (key >> 4u) * LENS_WORDS + 4u + (key & 15u)],
                    (level << 24u) | (id.y << 12u) | id.x);
        }
        // A scrolling dot can switch on stationary backing, including
        // ordinary facade geometry matched by TickerAt.
        if (solid && (hit.ticker || hit.emissionChanged) && dynamicEmission != SirenTag) dynamicEmission = 1u;
        if (dynamicEmission)
        {
            movingHit = true;
            // w = 0 keeps this out of the rigid displacement path.
            // Preserve only measured lens radiance above the scene ceiling.
            // Overlapping channels on the same housing have an ambiguous tag.
            const bool lens = dynamicEmission == SirenTag || (dynamicEmission >= FirstControlTag && dynamicEmission < FirstLampTag) ||
                (dynamicEmission == 1u && hit.vehicleOwner != 0u);
            reflectionMotion[id.xy] = float4(float(dynamicEmission), lens ? RadiancePeak(emission.rgb) : 0.0, 0, 0);
        }
        float3 sharp = solid && hit.ticker ? radiance : 0.0;
        float3 foregroundEmission = 0.0;
        if ((!debugView || debugView == 6u) && emissionDistance >= 0.0)
        {
            if (hitDist < 0.0)
            {
                hitDist = emissionDistance;
                radiance = SkyRadiance(ray.Direction);
            }
            if (emission.a <= 0.001 && emissionDistance < hitDist)
            {
                hitDist = emissionDistance;
                if (!dynamicEmission) reflectionMotion[id.xy] = 0.0;
            }
            foregroundEmission = VisibleEmission(radiance,emission,dynamicEmission,confidence);
            radiance *= emission.a;
            sharp *= emission.a;
        }
        if ((hitDist > 0.0 || paint) && (!debugView || debugView == 6u))
        {
            VehiclePane pane;
            float3 sourceTint;
            // The history depth follows the foreground on a sky miss. Glass
            // beyond a translucent source must still filter the visible sky.
            float reach = hitDist > 0.0 ? hitDist : min(ray.TMax,5.0);
            if (emissionDistance > 0.0 && emission.a > 0.001) reach = backgroundDistance;
            bool separate = emissionDistance > 0.0 && emissionDistance < reach;
            float3 through = TracePaneLayers(ray,reach,
                8u,paint,pane,false,separate ? emissionDistance : 0.0,sourceTint,true);
            foregroundEmission *= separate ? sourceTint : through;
            foregroundEmission += PaneDiffuseLight(pane.diffuse,pane.t,emissionDistance,emission.a);
            sharp = sharp*through + max(0.0,foregroundEmission);
            if (pane.t > 0.0 && pane.t < 5.0 && pane.weight > 0.002)
            {
                if (hitDist < 0.0) radiance = PaneSky(ray.Direction);
                float visibility = emissionDistance > 0.0 && emissionDistance < pane.t ? emission.a : 1.0;
                const float weight = visibility * pane.weight * (1.0 - smoothstep(3.0, 5.0, pane.t));
                const float3 reflected = VehiclePaneRadiance(ray, pane, eye);
                radiance = radiance * through + reflected * weight;
                sharp += reflected * weight;
                if (hitDist < 0.0 || weight > 0.5)
                {
                    if (!dynamicEmission) reflectionMotion[id.xy] = pane.motion;
                    hitDist = pane.t;
                }
                movingHit = true;
            }
            else radiance *= through;
            radiance += foregroundEmission;
        }
        float4 air = ReflectedAir(ray, hitDist);
        radiance = radiance * air.a + air.rgb;
        sharp *= air.a;
        // Keep the deterministic lobe separate from stochastic lighting.
        // Reconstruct checker holes per layer, then filter only the residual.
        if (passOptions.x && mirror && hitDist > 0.0 && !debugView && any(sharp > 0.0))
        {
            uint3 packed = uint3(round(PackCacheHdr(min(sharp, max(radiance,0.0))) * 1023.0));
            mirrorLayer[id.xy] = packed.x | (packed.y << 10) | (packed.z << 20);
            radiance = max(0.0, radiance - UnpackCacheHdr(float3(packed) / 1023.0));
        }
        // Pass lens radiance or a source tag through the motion UAV. History
        // stays in scene units so the same colour/depth tests run in view 6.
        if (debugView == 7u)
            reflectionMotion[id.xy] = float4(emission.rgb, 0);
        else if (debugView == 6u)
            reflectionMotion[id.xy] = float4(dynamicEmission ? 1 : 0, 0,
                !hybrid || solid ? 1 : foreground ? 2 : remote > 0.0 ? 3 : 4, 0);
    }

    outputReflection[id.xy] = float4(radiance, viewDepth);
    reflectionGuide[id.xy] = float4(PackOctNormal(shading), hitDist, PackGuideRoughness(rough, movingHit, dynamicEmission != 0u));
}

[numthreads(8,8,1)]
void Trace(uint3 id : SV_DispatchThreadID)
{
    ReflectionJob job;
    GatherReflection(id,job);
    if (job.viewDepth > 0.0) FinishReflection(job);
}

// A tile-local GPU work list. No full-screen payload, readback or overflow.
// The four queues group textured static meshes, vehicles, other dynamic
// materials and misses. All lanes reach every barrier, including partial tiles.
groupshared ReflectionJob reflectionJobs[64];
groupshared uint materialCounts, materialOrder[64];

[numthreads(8,8,1)]
void TraceSorted(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex)
{
    if (!lane) materialCounts = 0u;
    GroupMemoryBarrierWithGroupSync();
    ReflectionJob job;
    GatherReflection(id,job);
    bool active = job.viewDepth > 0.0;
    uint bin = 3u, rank = 0u;
    if (job.options & 32u)
    {
        uint family = instanceMeta.Load(job.surfaceHit.instanceId*MetaStride+MetaAlbedoAndFlags) >> 24u;
        bin = (family & 4u) ? 1u : (family & (8u|32u)) ? 2u : 0u;
    }
    // Park the payload before the prefix sum. Only the lane index moves.
    if (active) reflectionJobs[lane] = job;
    // At most 64 lanes contribute, so byte counters never carry. One
    // reservation per wave works on both wave32 and wave64.
    uint vote = active ? (1u << (bin * 8u)) : 0u;
    uint votes = WaveActiveSum(vote);
    uint base = 0u;
    if (WaveIsFirstLane()) InterlockedAdd(materialCounts,votes,base);
    rank = ((WaveReadLaneFirst(base) + WavePrefixSum(vote)) >> (bin*8u)) & 255u;
    GroupMemoryBarrierWithGroupSync();
    uint4 counts = (uint4(materialCounts,materialCounts,materialCounts,materialCounts) >> uint4(0,8,16,24)) & 255u;
    uint first = (bin > 0u ? counts.x : 0u) + (bin > 1u ? counts.y : 0u) + (bin > 2u ? counts.z : 0u);
    if (active) materialOrder[first+rank] = lane;
    AllMemoryBarrierWithGroupSync();
    if (lane < counts.x+counts.y+counts.z+counts.w)
        FinishReflection(reflectionJobs[materialOrder[lane]]);
}

float3 SharpRadiance(uint2 coord)
{
    if (!passOptions.x) return 0.0;
    uint word = mirrorLayer[coord];
    uint3 rgb = uint3(word, word >> 10u, word >> 20u) & 1023u;
    return UnpackCacheHdr(float3(rgb) / 1023.0);
}

// Keep the pane bounce separate from the temporal residual on every
// sampling lattice. Adaptive waves can mix checker and sparse fills.
void StoreFilledReflection(uint2 texel, float rough, float viewDepth, float2 normal, bool hit,
    float hitWeight, float hitSum, float3 sum, float3 sharpSum, bool dynamicTap, bool transientTap)
{
    if (rough >= 0.2) sum += sharpSum;
    else if (passOptions.x && hit && any(sharpSum > 0.0))
    {
        uint3 packed = uint3(round(PackCacheHdr(sharpSum / hitWeight) * 1023.0));
        mirrorLayer[texel] = packed.x | (packed.y << 10) | (packed.z << 20);
    }
    outputReflection[texel] = float4(hit ? sum / hitWeight : 0.0, viewDepth);
    reflectionGuide[texel] = float4(normal, hit ? hitSum / hitWeight : -1.0,
        PackGuideRoughness(rough, dynamicTap, hit && transientTap));
}

void FillCheckerTexel(uint2 texel, int2 pixel, float rough)
{
    bool valid;
    const float3 relativePos = RelativeWorldAt(pixel, valid);
    if (!valid) return;
    const float viewDepth = dot(worldToClip[3].xyz, relativePos);
    if (viewDepth <= 0.01 || viewDepth > 65000.0) return;
    const float tolerance = max(0.08, 0.02 * viewDepth);

    float3 sum = 0.0, sharpSum = 0.0;
    float total = 0.0, hitSum = 0.0, hitWeight = 0.0;
    float2 normal = 0.0;
    bool dynamicTap = false, transientTap = false;
    [unroll]
    for (int i = 0; i < 4; ++i)
    {
        const int2 offset = i < 2 ? int2(i * 2 - 1, 0) : int2(0, i * 2 - 5);
        const int2 tap = int2(texel) + offset;
        if (any(tap < 0) || any(tap >= int2(renderSize))) continue;
        if (reflectionMotion[tap].w < 0.0) continue;
        const float4 value = outputReflection[tap];
        const float4 guide = reflectionGuide[tap];
        if (value.a <= 0.0 || abs(value.a - viewDepth) > tolerance || abs(GuideRoughness(guide.w) - rough) > 0.12 || !all(isfinite(value))) continue;
        if (total == 0.0) normal = guide.xy;
        total += 1.0;
        if (guide.z > 0.0)
        {
            dynamicTap = dynamicTap || guide.w < 0.0;
            transientTap = transientTap || guide.w < -1.0;
            sum += value.rgb;
            // Only mirror taps can carry this layer. Allow FP16 rounding
            // of the guide around the paint cutoff.
            if (GuideRoughness(guide.w) < 0.201) sharpSum += SharpRadiance(tap);
            hitSum += guide.z;
            hitWeight += 1.0;
        }
    }
    if (total <= 0.0) return;
    const bool hit = hitWeight * 2.0 >= total;
    StoreFilledReflection(texel, rough, viewDepth, normal, hit, hitWeight, hitSum, sum, sharpSum, dynamicTap, transientTap);
}

[numthreads(8, 8, 1)]
void FillReflection(uint3 id : SV_DispatchThreadID)
{
    if (!RemapTile(id)) return;
    if (any(id.xy >= renderSize)) return;
    const int stride = -int(reflectionMotion[id.xy].w);
    if (stride <= 0) return;
    const int2 pixel = int2(id.xy);
    const float3 n = DecodeGBufferNormal(gbufferNormal[pixel]);
    bool reflective;
    const float rough = ReceiverRoughness(gbufferSpecular[pixel], n, reflective);
    if (!reflective) return;

    if (stride == 1)
    {
        FillCheckerTexel(id.xy, pixel, rough);
        return;
    }

    bool valid;
    const float3 relativePos = RelativeWorldAt(pixel, valid);
    if (!valid) return;
    const float viewDepth = dot(worldToClip[3].xyz, relativePos);
    if (viewDepth <= 0.01 || viewDepth > 65000.0) return;
    const float tolerance = max(0.08, 0.02 * viewDepth);

    const int2 base = int2(id.xy) & ~(stride - 1);
    const float2 f = float2(int2(id.xy) - base) / float(stride);
    float3 sum = 0.0, sharpSum = 0.0;
    float total = 0.0, hitSum = 0.0, hitWeight = 0.0, best = 0.0;
    float2 normal = 0.0;
    bool dynamicTap = false, transientTap = false;
    [unroll]
    for (int i = 0; i < 4; ++i)
    {
        const int2 corner = int2(i & 1, i >> 1);
        const int2 tap = base + corner * stride;
        const float2 weights = lerp(1.0 - f, f, float2(corner));
        const float weight = weights.x * weights.y;
        if (weight <= 0.0 || any(tap >= int2(renderSize))) continue;
        if (reflectionMotion[tap].w < 0.0) continue;
        const float4 value = outputReflection[tap];
        const float4 guide = reflectionGuide[tap];
        if (value.a <= 0.0 || abs(value.a - viewDepth) > tolerance || abs(GuideRoughness(guide.w) - rough) > 0.12 || !all(isfinite(value))) continue;
        total += weight;
        if (weight > best)
        {
            best = weight;
            normal = guide.xy;
        }
        if (guide.z > 0.0)
        {
            dynamicTap = dynamicTap || guide.w < 0.0;
            transientTap = transientTap || guide.w < -1.0;
            sum += value.rgb * weight;
            if (GuideRoughness(guide.w) < 0.201) sharpSum += SharpRadiance(tap) * weight;
            hitSum += guide.z * weight;
            hitWeight += weight;
        }
    }
    if (total <= 0.0) return;
    const bool hit = hitWeight * 2.0 >= total;
    StoreFilledReflection(id.xy, rough, viewDepth, normal, hit, hitWeight, hitSum, sum, sharpSum, dynamicTap, transientTap);
}

// Only current-frame inputs share a footprint. Reprojected history
// and per-object displacement stay in their original coordinate systems.
groupshared float4 temporalColor[100];
groupshared float4 temporalGuide[100];
groupshared float3 temporalNormal[100];

float4 CurrentTap(int2 pixel, int index)
{
    [branch]
    if (disabledOptimizations & 262144u) return outputReflection[pixel];
    return temporalColor[index];
}

float4 CurrentGuide(int2 pixel, int index)
{
    [branch]
    if (disabledOptimizations & 262144u) return reflectionGuide[pixel];
    return temporalGuide[index];
}

float3 CurrentNormal(float2 encoded, int index)
{
    if (disabledOptimizations & 262144u) return UnpackOctNormal(encoded);
    return temporalNormal[index];
}

[numthreads(8, 8, 1)]
void Temporal(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex)
{
    const bool dispatched = RemapTile(id);
    const int centreIndex = int(lane / 8u + 1u) * 10 + int(lane % 8u + 1u);
    const bool tiled = !(disabledOptimizations & 262144u);
    if (tiled)
    {
        const int2 origin = int2(id.xy & ~7u) - 1;
        for (uint j = lane; j < 100u; j += 64u)
        {
            const int2 p = origin + int2(j % 10u,j / 10u);
            if (!dispatched || any(p < 0) || any(p >= int2(renderSize))) continue;
            const float4 g = reflectionGuide[p];
            temporalColor[j] = outputReflection[p];
            temporalGuide[j] = g;
            temporalNormal[j] = UnpackOctNormal(g.xy);
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if (!dispatched || any(id.xy >= renderSize)) return;
    const uint2 coord = id.xy;
    const float4 current = CurrentTap(int2(coord),centreIndex);
    float4 guide = CurrentGuide(int2(coord),centreIndex);
    const bool transientHit = guide.w < -1.0;
    const bool movingHit = guide.w < 0.0;
    guide.w = GuideRoughness(guide.w);

    float4 color = 0.0;
    float4 geometry = 0.0;

    // A traced miss has no surface radiance to accumulate. Preserve its
    // signed guide for environment validation and resolve the sky in game.
    if (current.a > 0.0 && guide.z < 0.0 && !transientHit)
        geometry = float4(guide.xy, current.a, guide.z);
    else if (current.a > 0.0)
    {
        bool valid;
        const float3 relativePos = RelativeWorldAt(int2(coord), valid);
        float3 previousColor = 0.0;
        float blend = 1.0;
        float motionFactor = 0.0;
        color.a = guide.z > 0.0 ? 1.0 : 0.0;
        geometry = float4(guide.xy, current.a, guide.z);

        // Mirror-image reprojection for smooth receivers, surface reprojection for rough receivers (FEAR ResolveReflection)
        const bool virtualImage = !transientHit && guide.z > 0.0 && guide.w < 0.2;
        float4 objectMotion = reflectionMotion[coord];
        const bool interpolated = objectMotion.w < 0.0;
        // Fill never writes the motion UAV. Follow a matching traced neighbour for checkerboard car hits.
        if (movingHit && !transientHit && virtualImage && objectMotion.w == -1.0)
        {
            float best = max(0.1, guide.z * 0.04);
            [unroll]
            for (int j = 0; j < 4; ++j)
            {
                const int2 side = j < 2 ? int2(j * 2 - 1, 0) : int2(0, j * 2 - 5);
                const int2 tap = int2(coord) + side;
                const int slot = centreIndex + side.y * 10 + side.x;
                if (any(tap < 0) || any(tap >= int2(renderSize))) continue;
                const float4 other = CurrentGuide(tap,slot);
                const float difference = abs(other.z - guide.z);
                if (other.w < 0.0 && difference < best && reflectionMotion[tap].w > 0.0 &&
                    abs(CurrentTap(tap,slot).a - current.a) < max(0.08, current.a * 0.02))
                {
                    best = difference;
                    objectMotion = reflectionMotion[tap];
                }
            }
        }
        // A negative hit distance stores the source tag instead of depth.
        // Mixed layers, checker fills and debug colours have no unique source.
        float expectedTag = 0.0;
        if (transientHit)
        {
            geometry.w = TransientEmission;
            if (!debugView && objectMotion.w == 0.0 && objectMotion.x >= FirstControlTag && guide.z > 0.0)
            {
                const uint tag = uint(objectMotion.x);
                geometry.w = -1.0 - float(tag);
                // Re-trace this pixel on the next checker phase, without
                // ever blending a previous flash into the current one.
                if (tag == SirenTag) expectedTag = 0.0;
                else if (tag >= FirstLampTag)
                {
                    const uint lamp = tag - FirstLampTag;
                    const uint oldLamp = lampHistory[lamp >> 2u][lamp & 3u];
                    if (oldLamp != 0u) expectedTag = -1.0 - float(FirstLampTag + oldLamp - 1u);
                }
                else if (tag >= FirstBandTag)
                    expectedTag = geometry.w; // band, revision and visibility must all match
                else
                {
                    const uint index = tag - FirstControlTag;
                    const uint row = index >> 4u;
                    const uint channel = index & 15u;
                    const uint mapping = lensHistory[row >> 2u][row & 3u];
                    const uint oldRow = mapping >> 16u;
                    if (oldRow != 0u && (mapping & (1u << channel)) == 0u)
                        expectedTag = -1.0 - float(FirstControlTag + (oldRow - 1u) * 16u + channel);
                }
            }
        }
        const float3 mirrored = objectMotion.w > 0.0 ? reflect(objectMotion.xyz, UnpackOctNormal(guide.xy)) : 0.0;
        const float3 followed = virtualImage ? relativePos + normalize(relativePos) * guide.z + mirrored : relativePos;

        if ((flags & FlagHistoryValid) != 0u && valid && (!transientHit || expectedTag < TransientEmission))
        {
            const float4 previous = mul(relativeWorldToPreviousClip, float4(followed, 1.0));
            if (previous.w > 0.01)
            {
                const float2 ndc = previous.xy / previous.w;
                const float2 pixel = (ndc * float2(0.5, -0.5) + 0.5) * float2(renderSize) + previousJitter - 0.5;
                const int2 base = int2(floor(pixel));
                const float2 f = frac(pixel);
                const float3 normal = UnpackOctNormal(guide.xy);
                float4 history = 0.0;
                float total = 0.0, hitTotal = 0.0, hitWeight = 0.0;
                [unroll]
                for (int i = 0; i < 4; ++i)
                {
                    const int2 corner = int2(i & 1, i >> 1);
                    const int2 tap = base + corner;
                    if (any(tap < 0) || any(tap >= int2(renderSize))) continue;
                    const float4 old = parity == 0u ? reflectionGeometryA[tap] : reflectionGeometryB[tap];
                    if ((transientHit ? old.w != expectedTag : old.w <= TransientEmission) || old.z <= 0.0 || (!virtualImage && abs(old.z - previous.w) > max(0.08, previous.w * 0.02)) ||
                        dot(normal, UnpackOctNormal(old.xy)) < 0.94) continue;
                    const bool currentHit = guide.z > 0.0, oldHit = old.w > 0.0;
                    if (!transientHit && currentHit != oldHit) continue;
                    if (!transientHit && currentHit && (movingHit || guide.w < 0.2) &&
                        abs(guide.z - old.w) > max(0.2, min(guide.z, old.w) * 0.08)) continue;
                    const float4 oldColor = parity == 0u ? reflectionHistoryA[tap] : reflectionHistoryB[tap];
                    // A car can move across the receiver with unchanged lights.
                    if (transientHit && (oldColor.a < 0.9 ||
                        RadiancePeak(abs(oldColor.rgb - current.rgb)) > 0.02 + 0.2 * RadiancePeak(current.rgb))) continue;
                    const float2 weights = lerp(1.0 - f, f, float2(corner));
                    const float weight = weights.x * weights.y;
                    history += oldColor * weight;
                    total += weight;
                    if (oldHit)
                    {
                        hitTotal += old.w * weight;
                        hitWeight += weight;
                    }
                }
                if (total > 0.2)
                {
                    const float motionPx = length(pixel - float2(coord));
                    motionFactor = saturate((motionPx - 1.0) / 8.0);
                    blend = lerp(0.65, 0.40, saturate(guide.w * 2.0));
                    blend = lerp(blend, 0.92, motionFactor);
                    if (interpolated)
                        blend *= lerp(0.5, 0.85, motionFactor);
                    if (movingHit && (!virtualImage || objectMotion.w <= 0.0)) blend = max(blend, 0.88);
                    history /= total;
                    previousColor = history.rgb;
                    color.a = lerp(history.a, color.a, blend);
                    if (hitWeight > 0.0 && color.a > 0.08)
                    {
                        const float oldHit = hitTotal / hitWeight;
                        geometry.w = guide.z > 0.0 ? lerp(oldHit, guide.z, blend) : oldHit;
                    }
                }
            }
        }

        // 3x3 neighbourhood variance clamp + relative firefly limit
        const float tolerance = max(0.08, 0.02 * current.a);
        float3 m1 = current.rgb;
        float3 m2 = current.rgb * current.rgb;
        float count = 1.0;
        // Do not include the centre in its own outlier bound.
        float maxNeighbor = 0.0;
        const float3 receiverNormal = CurrentNormal(guide.xy,centreIndex);
        const bool fresh = blend >= 1.0;
        // A fresh smooth or moving hit uses neither the history clamp nor
        // the rough-surface outlier limit.
        [branch]
        if (!tiled || !fresh || (!movingHit && guide.w >= 0.25 && !debugView))
        {
            [unroll]
            for (int y = -1; y <= 1; ++y)
            {
                [unroll]
                for (int x = -1; x <= 1; ++x)
                {
                    if (x == 0 && y == 0) continue;
                    const int2 tap = int2(coord) + int2(x, y);
                    if (any(tap < 0) || any(tap >= int2(renderSize))) continue;
                    const int slot = centreIndex + y * 10 + x;
                    const float4 val = CurrentTap(tap,slot);
                    if (val.a <= 0.0 || abs(val.a - current.a) > tolerance || !all(isfinite(val))) continue;
                    const float4 nearby = CurrentGuide(tap,slot);
                    if ((nearby.w < 0.0) != movingHit || abs(GuideRoughness(nearby.w) - guide.w) > 0.12 ||
                        dot(receiverNormal, CurrentNormal(nearby.xy,slot)) < 0.92 ||
                        (nearby.z > 0.0) != (guide.z > 0.0)) continue;
                    if (guide.w < 0.3 && abs(nearby.z-guide.z) > max(0.25, 0.12*guide.z)) continue;
                    m1 += val.rgb;
                    m2 += val.rgb * val.rgb;
                    count += 1.0;
                    maxNeighbor = max(maxNeighbor, RadiancePeak(val.rgb));
                }
            }
        }
        // Preserve narrow bright sources seen on consecutive frames or on
        // mirror-like surfaces. Reject an isolated rough-ray spike before moments.
        const float reference = max(maxNeighbor, fresh ? 0.0 : RadiancePeak(previousColor));
        const float3 bounded = !movingHit && count >= 5.0 && guide.w >= 0.25 && !debugView
            ? LimitRadiance(current.rgb, max(1.0, 3.0 * reference)) : current.rgb;
        const float3 mean = (m1 - current.rgb + bounded) / count;
        const float3 sigma = sqrt(max(0.0, (m2 - current.rgb * current.rgb + bounded * bounded) / count - mean * mean));
        if (!fresh && count >= 3.0)
        {
            const float sigmaScale = lerp(lerp(1.25, 2.0, saturate(guide.w * 2.0)), 0.75, motionFactor);
            const float3 reach = sigma * sigmaScale + 0.005;
            // Clip along the colour difference to avoid RGB channel shifts.
            const float3 difference = previousColor - mean;
            previousColor = mean + difference / max(1.0, RadiancePeak(abs(difference) / reach));
            if (guide.z > 0.0 && !movingHit && guide.w >= 0.25 && !debugView)
            {
                const float noise = RadiancePeak(sigma) / (0.04 + RadiancePeak(mean));
                const float stable = 1.0 - smoothstep(0.08,0.5,
                    RadiancePeak(abs(previousColor-mean)) / (0.06 + RadiancePeak(mean)));
                blend *= 1.0 - 0.52 * stable * saturate(noise*2.0) * (1.0-motionFactor);
            }
        }
        // Smooth reflections follow light changes separately from diffuse GI.
        // Require neighbourhood support before reacting to a bright, noisy ray.
        if (!fresh && guide.z > 0.0 && guide.w < 0.2 && count >= 3.0)
        {
            float change = RadiancePeak(abs(bounded - previousColor));
            float scale = 0.03 + RadiancePeak(sigma) + 0.15 * RadiancePeak(mean);
            blend = lerp(blend, 1.0, smoothstep(scale, 2.0 * scale, change));
        }
        color.rgb = guide.z > 0.0 || fresh ? lerp(previousColor, bounded, blend) : previousColor;
    }

    if (parity == 0u)
    {
        reflectionHistoryB[coord] = color;
        reflectionGeometryB[coord] = geometry;
    }
    else
    {
        reflectionHistoryA[coord] = color;
        reflectionGeometryA[coord] = geometry;
    }
}

// One 8x8 output tile with a two-texel halo. All lanes participate, including
// padded dispatch groups and lanes outside a partial last tile.
groupshared float4 tileColor[144];
groupshared float4 tileGuide[144];
groupshared float2 tileDepthNormalZ[144];
groupshared uint needHalo;

void LoadFilterTap(uint index, int2 p)
{
    const int2 q = clamp(p, int2(0,0), int2(renderSize) - 1);
    tileColor[index] = parity == 0u ? reflectionHistoryB[q] : reflectionHistoryA[q];
    const float depth = parity == 0u ? reflectionGeometryB[q].z : reflectionGeometryA[q].z;
    float4 guide = reflectionGuide[q];
    float normalZ = 0.0;
    if (!(disabledOptimizations & 131072u))
    {
        const float3 normal = UnpackOctNormal(guide.xy);
        guide.xy = normal.xy;
        normalZ = normal.z;
    }
    tileDepthNormalZ[index] = float2(depth,normalZ);
    tileGuide[index] = guide;
}

float3 FilterNormal(float2 xy, int index)
{
    if (disabledOptimizations & 131072u) return UnpackOctNormal(xy);
    return float3(xy,tileDepthNormalZ[index].y);
}

// Bits identify the left, right, top and bottom edges reached by a 5x5 filter.
uint FilterEdges(uint x, uint y, uint upper)
{
    return (x < 2u ? 1u : x >= upper ? 2u : 0u) |
           (y < 2u ? 4u : y >= upper ? 8u : 0u);
}

[numthreads(8, 8, 1)]
void Filter(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex)
{
    const bool dispatched = RemapTile(id);
    const int2 origin = int2(id.xy & ~7u) - 2;
    const int centreIndex = int(lane / 8u + 2u) * 12 + int(lane % 8u + 2u);
    if (lane == 0u) needHalo = 0u;
    LoadFilterTap(uint(centreIndex), int2(id.xy));
    GroupMemoryBarrierWithGroupSync();
    const bool spatial = dispatched && all(id.xy < renderSize) && tileGuide[centreIndex].w >= 0.25 &&
        tileColor[centreIndex].a > 0.08 && tileDepthNormalZ[centreIndex].x > 0.0;
    const uint edges = (disabledOptimizations & 131072u) ? 15u : FilterEdges(lane % 8u,lane / 8u,6u);
    const uint waveEdges = WaveActiveBitOr(spatial ? edges : 0u);
    if (waveEdges && WaveIsFirstLane()) InterlockedOr(needHalo,waveEdges);
    GroupMemoryBarrierWithGroupSync();
    if (needHalo != 0u)
    {
        // Four full rows and two columns on each side of the eight interior rows.
        for (uint j = lane; j < 80u; j += 64u)
        {
            const uint x = j < 48u ? j % 12u : (j % 4u) + ((j & 2u) ? 8u : 0u);
            const uint y = j < 48u ? j / 12u + (j >= 24u ? 8u : 0u) : 2u + (j - 48u) / 4u;
            // Corner samples require both adjacent edges. The union can
            // overfetch corners but never drops a tap requested by a lane.
            const uint required = FilterEdges(x,y,10u);
            if ((needHalo & required) == required)
                LoadFilterTap(y * 12u + x, origin + int2(x, y));
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (!dispatched || any(id.xy >= renderSize)) return;
    const uint2 coord = id.xy;
    // Temporal has consumed the rigid displacement. Reuse its texture for previous-current UV.
    const bool enhanced = (flags & FlagEnhancedInputs) != 0u;
    const bool overlay = tileGuide[centreIndex].w < -1.0;
    const float4 displacement = (enhanced || overlay || debugView >= 6u) ? reflectionMotion[coord] : 0.0;
    if (enhanced) reflectionMotion[coord] = 0.0;
    if (all(coord == 0u))
    {
        outputReflection[coord] = float4(frame & 2047u, (frame >> 11) & 2047u, frame >> 22, 0.0);
        return;
    }
    const float4 centre = tileColor[centreIndex];
    const float depthC = tileDepthNormalZ[centreIndex].x;
    if (depthC <= 0.0)
    {
        outputReflection[coord] = 0.0;
        return;
    }
    if (debugView == 7u)
    {
        outputReflection[coord] = float4(displacement.xyz, depthC);
        return;
    }
    if (debugView == 6u)
    {
        const float tag = displacement.z;
        const float3 tint = tag == 4 ? float3(0,1,1) : tag == 3 ? float3(0,1,0) :
            tag == 2 ? float3(1,0.6,0) : tag == 1 ? float3(1,0,0) : float3(0.08,0.08,0.08);
        outputReflection[coord] = float4(tint, depthC);
        return;
    }
    if (centre.a <= 0.08)
    {
        // The distant sky has angular motion only. Camera translation
        // must not drag it across a smooth receiver.
        if (enhanced && (flags & FlagHistoryValid) && tileGuide[centreIndex].z < 0.0)
        {
            bool skyValid;
            float3 relative = RelativeWorldAt(int2(coord), skyValid);
            float4 clip = mul(relativeWorldToPreviousClip, float4(relative, 0.0));
            if (skyValid && clip.w > 0.01)
            {
                float2 oldUv = clip.xy / clip.w * float2(0.5,-0.5) + 0.5;
                float2 nowUv = (float2(coord) + 0.5 - jitter) / float2(renderSize);
                if (all(oldUv >= 0.0) && all(oldUv <= 1.0))
                    reflectionMotion[coord] = float4(oldUv - nowUv, 0.0, saturate(1.0 - 4.0 * GuideRoughness(tileGuide[centreIndex].w)));
            }
        }
        // Negative alpha encodes a traced sky miss at depthC (distinct from 0 = untraced/disoccluded).
        outputReflection[coord] = float4(0.0, 0.0, 0.0, -depthC);
        return;
    }

    float4 guide = tileGuide[centreIndex];
    const bool movingHit = guide.w < 0.0;
    guide.w = GuideRoughness(guide.w);
    const float3 normal = FilterNormal(guide.xy,centreIndex);
    if (enhanced && (flags & FlagHistoryValid) && guide.z > 0.0 && guide.w < 0.25 && (!movingHit || displacement.w > 0.0))
    {
        bool valid;
        const float3 relativePos = RelativeWorldAt(int2(coord), valid);
        const float3 virtualPos = relativePos + normalize(relativePos) * guide.z + reflect(displacement.xyz, normal);
        const float4 old = mul(relativeWorldToPreviousClip, float4(virtualPos, 1.0));
        if (valid && old.w > 0.01)
        {
            const float2 prevUv = old.xy / old.w * float2(0.5, -0.5) + 0.5;
            const float2 nowUv = (float2(coord) + 0.5 - jitter) / float2(renderSize);
            if (all(prevUv >= 0.0) && all(prevUv <= 1.0))
                reflectionMotion[coord] = float4(prevUv - nowUv, 0.0, saturate(1.0 - guide.w * 4.0));
        }
    }
    const float spread = 0.5 + 0.75 * guide.w;
    const float tolerance = max(0.08, 0.02 * depthC);
    float3 sum = centre.rgb;
    float weight = 1.0;

    [branch]
    if (!movingHit && guide.w >= 0.25)
    {
        bool smallKernel = false;
        if ((flags & FlagFilter) && (flags & FlagHistoryValid) && centre.a > 0.96)
        {
            const float4 old = parity == 0u ? reflectionHistoryA[coord] : reflectionHistoryB[coord];
            const float4 oldGeo = parity == 0u ? reflectionGeometryA[coord] : reflectionGeometryB[coord];
            const float delta = RadiancePeak(abs(centre.rgb - old.rgb)) / (0.05 + RadiancePeak(centre.rgb));
            if (old.a > 0.96 && abs(oldGeo.z - depthC) < tolerance && dot(normal, UnpackOctNormal(oldGeo.xy)) > 0.98)
            {
                smallKernel = delta < 0.06;
                if (delta < 0.005 && guide.w < 0.35)
                {
                    outputReflection[coord] = float4(min(centre.rgb, 8.0), depthC);
                    return;
                }
            }
        }
        // Separable Gaussian factors. One exponential per pixel.
        const float g = exp(-0.5 / (spread * spread));
        const float gauss[3] = { 1.0, g, g*g*g*g };
        // Keep only one row of taps live at once.
        [loop]
        for (int y = -2; y <= 2; ++y)
        {
            if (smallKernel && abs(y) > 1) continue;
            [unroll]
            for (int x = -2; x <= 2; ++x)
            {
                if (x == 0 && y == 0) continue;
                const int2 tap = int2(coord) + int2(x, y);
                if (any(tap < 0) || any(tap >= int2(renderSize))) continue;
                if (smallKernel && abs(x) > 1) continue;
                const int k = centreIndex + y * 12 + x;
                const float4 value = tileColor[k];
                const float depthT = tileDepthNormalZ[k].x;
                if (value.a <= 0.08 || depthT <= 0.0 || abs(depthT - depthC) > tolerance) continue;
                const float4 other = tileGuide[k];
                if (abs(GuideRoughness(other.w) - guide.w) > 0.12 || dot(normal, FilterNormal(other.xy,k)) < 0.9) continue;
                if (other.w < 0.0 || (other.z > 0.0) != (guide.z > 0.0)) continue;
                const float minRange = (qualityFlags & 4u) ? 0.35 : 0.09;
                const float range = abs(other.z-guide.z) / max(minRange,guide.z * (0.1+guide.w));
                const float w = gauss[abs(x)] * gauss[abs(y)] * value.a / (1.0+range*range);
                sum += value.rgb * w;
                weight += w;
            }
        }
    }
    // Bound each sample before the game reprojects it. Ordinary surfaces
    // retain the SSR ceiling. Native stop lamps can exceed 20 in this buffer.
    const float ceiling = overlay && displacement.w == 0.0 ? clamp(displacement.y, 8.0, 32.0) : 8.0;
    outputReflection[coord] = float4(min(sum / weight + SharpRadiance(coord), ceiling), depthC);
}

// Half-resolution incident diffuse radiance and fractional occlusion of the already shaded HDR input.
// RGB is signed incident light before receiver albedo. Alpha is the
// temporal mean squared innovation, negative for a missing sample.
RWTexture2D<float4> fastLighting : register(u28);
RWTexture2D<float4> oldFastLighting : register(u29);
RWTexture2D<float4> lightingDelta : register(u9);
RWTexture2D<float4> litComposite : register(u10);
RWTexture2D<float4> previousLighting : register(u13);
RWTexture2D<float4> lightingSurface : register(u14);
RWTexture2D<float4> previousSurface : register(u15);
static const uint FlagLightingHistory = 1u << 27;

float3 SurfaceWaveNormal(float2 xy, float3 pos, out float2 nearWake, out float2 ripple);
float3 SceneWaterTransmission(float3 pos, float3 view, float3 n);

float3 SceneDiagnostic(uint2 pixel, HitInfo hit, bool solid, bool water, float2 waveXY)
{
    if (debugView == 9u)
    {
        // Compare distances along the same jittered ray. The opaque depth
        // buffer excludes water, so do not mark the bed as a missing surface.
        if (water) return float3(0.0,0.35,0.8);
        bool valid;
        const float3 raster = RelativeWorldAt(int2(pixel), valid);
        if (!valid) return solid ? float3(0.0,0.9,0.65) : 0.0;
        if (!solid) return float3(1,0,0);
        const float reference = length(raster);
        const float tolerance = max(0.05, 0.005 * reference);
        if (hit.t > reference + tolerance) return float3(1,0.32,0);
        if (hit.t < reference - tolerance) return float3(0.0,0.9,0.65);
        return (0.04 + 0.18 * abs(hit.worldNormal.z)).xxx;
    }
    if (water)
    {
        if (debugView == 11u)
            return 0.5 + 0.5 * float3(waveXY, sqrt(saturate(1.0 - dot(waveXY,waveXY))));
        return float3(0.0,0.35,0.8);
    }
    if (!solid) return 0.0;
    if (debugView == 10u) return hit.albedo;
    if (debugView == 11u) return 0.5 + 0.5 * hit.worldNormal;
    if (debugView == 12u) return float3(hit.roughness, saturate(hit.specular * 4.0), hit.dynamic ? 1.0 : 0.0);
    if (debugView == 13u)
    {
        const uint key = Hash(hit.meshKey + 1u);
        return 0.08 + 0.92 * float3(key & 255u, (key >> 8u) & 255u, (key >> 16u) & 255u) / 255.0;
    }
    if (!hit.diffuseSlot) return float3(1,0,0.6);
    const uint2 size = texturePool.Load2((hit.diffuseSlot - 1u) * 16u + 4u);
    if (!all(size)) return float3(1,0,0);
    if (max(size.x,size.y) > 256u) return float3(0.65,0.35,1.0);
    if (max(size.x,size.y) > 128u) return float3(0.0,0.85,1.0);
    return max(size.x,size.y) <= 64u ? float3(1,0.5,0) : float3(0.08,0.7,0.2);
}

// Inspect the resident TLAS from the camera. Use the water guide only
// for surface placement and waves. No raster colour or SSR fill.
[numthreads(8, 8, 1)]
void TraceScene(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= renderSize)) return;
    bool valid;
    const float3 nearPoint = UnprojectRelative(float2(id.xy) + 0.5, 0.0, valid);
    RayDesc ray;
    ray.Origin = EyePosition();
    ray.TMin = length(nearPoint);
    if (!valid || ray.TMin <= 1e-5)
    {
        litComposite[id.xy] = float4(0,0,0,1);
        return;
    }
    ray.Direction = nearPoint / ray.TMin;
    ray.TMax = max(ray.TMin + 1.0, farClip * ray.TMin / max(nearClip, 1e-5));

    float4 guide = 0.0;
    if (waterFlags) guide = waterGuide[id.xy];
    const float waterT = guide.z / max(1e-6, dot(worldToClip[3].xyz, ray.Direction));
    const bool covered = waterT > ray.TMin && waterT < ray.TMax && all(isfinite(guide));
    // Test only for foreground geometry. The refracted ray samples the bed.
    if (covered) ray.TMax = waterT;
    HitInfo hit;
    bool solid = TraceMaterial(ray, RAY_FLAG_NONE, false, hit, false, CameraMask);
    const bool water = covered && !solid;
    if (debugView >= 9u)
    {
        litComposite[id.xy] = float4(SceneDiagnostic(id.xy, hit, solid, water, guide.xy), 1.0);
        return;
    }
    float3 underwater = 0.0;
    float fresnel = 1.0;
    float3 cameraGlass = 1.0;
    if (water)
    {
        const float3 position = ray.Origin + ray.Direction * waterT;
        float2 wake, ripple;
        float3 n = SurfaceWaveNormal(guide.xy, position, wake, ripple);
        const float3 view = ray.Direction;
        if (dot(view, n) >= 0.0 || reflect(view,n).z <= 0.0) n = float3(0,0,1);
        fresnel = 0.0204 + 0.9796 * pow(1.0 - saturate(dot(-view,n)), 5.0);
        cameraGlass = PaneTransmission(ray, waterT, 8u | StorefrontMask);
        if (fresnel < 0.999) underwater = SceneWaterTransmission(position, view, n);
        // Reuse the primary shading path for the reflected scene, including
        // sky misses, active lenses, transparent panes and local lights.
        ray.Origin = position + float3(0,0,0.045);
        ray.Direction = reflect(view,n);
        ray.TMin = 0.05;
        ray.TMax = maxRayDistance;
        solid = TraceMaterial(ray, RAY_FLAG_NONE, false, hit);
    }
    const float distanceToSurface = solid ? hit.t : ray.TMax;
    float3 colour = SkyRadiance(ray.Direction);
    if (solid)
    {
        const float3 position = ray.Origin + ray.Direction * hit.t;
        if (!ShadeTicker(hit, position, -ray.Direction, colour))
            colour = RebuiltLight(hit, position, -ray.Direction, PrimaryLightOptions(id.y*renderSize.x+id.x));
    }
    float t;
    uint tag;
    const uint glassMask = 8u | StorefrontMask;
    const float4 emission = ReflectionEmission(ray, distanceToSurface, t, tag, EmitterCoverOwner(hit),glassMask);
    float3 sourceTint, surfaceLight;
    const float3 through = PanePair(ray,distanceToSurface,t,emission.a,glassMask,sourceTint,surfaceLight);
    colour = colour*through*emission.a + surfaceLight;
    if (t >= 0.0) colour += emission.rgb * sourceTint;
    if (water) colour = cameraGlass * lerp(underwater, colour, fresnel);
    litComposite[id.xy] = float4(all(isfinite(colour)) ? clamp(colour, 0.0, 65504.0) : 0.0, 1.0);
}

// Motion is previous minus current UV without jitter. The camera transform
// remains the depth reference and a fallback for invalid object vectors.
float2 PreviousReceiver(uint2 pixel, float4 prev)
{
    const float2 velocity = receiverMotion[pixel];
    if (all(isfinite(velocity)) && all(abs(velocity) <= 1.0))
        return float2(pixel) + 0.5 - jitter + velocity * float2(renderSize) + previousJitter;
    return (prev.xy / prev.w * float2(0.5,-0.5) + 0.5) * float2(renderSize) + previousJitter;
}

#ifdef DXR_RASTER
uint2 RasterPhaseOffset(uint serial, uint2 base)
{
    uint phase = CameraPhase(serial,base.x+1u >= renderSize.x,base.y+1u >= renderSize.y);
    return uint2(phase&1u,phase>>1u);
}

int2 PreviousRasterCell(float2 projected)
{
    // Reject off-screen projections before snapping the edge cells.
    if (any(projected < 0.0) || any(projected >= float2(renderSize))) return int2(-32,-32);
    uint2 base = uint2(projected) & ~1u;
    float2 offset = float2(RasterPhaseOffset(frame-1u,base));
    int2 cell = int2(floor((projected - offset + 0.5) * 0.5));
    return clamp(cell,int2(0,0),int2((renderSize-1u)>>1u));
}
#endif

int2 PreviousCell(float2 projected)
{
    const uint oldFrame = frame - 1u;
    const float2 offset = float2(oldFrame & 1u, (oldFrame >> 1u) & 1u);
    return int2(floor((projected - offset + 0.5) * 0.5));
}


// Only reuse a confirmed opaque building blocker once. A clear sample always
// traces the whole scene so newly arrived dynamic casters remain visible.
bool ReuseBuildingShadow(uint2 pixel, float3 relativePos, float3 n)
{
    if (!(flags & 0x80000000u) || !(flags & FlagLightingHistory) ||
        !(flags & FlagHistoryValid) || !(frame & 1u)) return false;
    const float4 prev = mul(relativeWorldToPreviousClip, float4(relativePos, 1.0));
    if (prev.w < 15.0) return false;
    const float2 projected = (prev.xy / prev.w * float2(0.5,-0.5) + 0.5) * float2(renderSize) + previousJitter;
    if (length(projected - (float2(pixel) + 0.5)) > 2.0) return false;
    if (length(PreviousReceiver(pixel, prev) - projected) > 0.5 || receiverReactive[pixel] > 0.1) return false;
    const int2 tap = PreviousCell(projected);
    if (any(tap < 0) || any(tap * 2 >= int2(renderSize))) return false;
    const float4 guide = previousSurface[tap];
    return guide.w < 0.0 && abs(guide.z - prev.w) < prev.w * 0.002 &&
        dot(UnpackOctNormal(guide.xy), n) > 0.99;
}

float4 AccumulateLighting(uint2 cell, uint2 pixel, float3 relativePos, float3 n, float4 sampleValue, bool building,
    out float4 fastSample)
{
    const float depth = dot(worldToClip[3].xyz, relativePos);
    const float luma = dot(max(sceneColor[pixel].rgb, 0.0), float3(0.2126, 0.7152, 0.0722));
    lightingSurface[cell] = float4(PackOctNormal(n), depth, building ? -max(luma, 0.0001) : luma);
    fastSample = float4(clamp(sampleValue.rgb, -64.0, 64.0), 0.0);
    if (!(flags & FlagHistoryValid)) return sampleValue;
    const float4 prev = mul(relativeWorldToPreviousClip, float4(relativePos, 1.0));
    if (prev.w <= 0.01) return sampleValue;
    const float2 projected = PreviousReceiver(pixel, prev);
    if (any(projected < 0.0) || any(projected >= float2(renderSize))) return sampleValue;
    const int2 tap = PreviousCell(projected);
    if (any(tap < 0) || any(tap * 2 >= int2(renderSize))) return sampleValue;
    const float velocity = length(projected - (float2(pixel) + 0.5));
    const float trust = 1.0 - saturate(receiverReactive[pixel]);
    const float depthLimit = max(0.06, prev.w * 0.012);
    const float4 guide = previousSurface[tap];
    const float4 history = previousLighting[tap];
    float4 result = sampleValue;
    // Keep the original short response and nearest sample for shadows and AO.
    if (guide.z > 0.0 && abs(guide.z - prev.w) <= depthLimit && all(isfinite(history)))
    {
        const float alignment = smoothstep(0.82, 0.97, dot(UnpackOctNormal(guide.xy), n));
        const float reactive = abs(abs(guide.w) - luma) / max(0.04, max(abs(guide.w), luma));
        const float keep = alignment * trust * (1.0 - smoothstep(0.12, 0.55, reactive)) * lerp(0.84, 0.46, saturate(velocity / 16.0));
        // Visibility can change even on a stationary, uniformly lit receiver.
        const float edge = smoothstep(0.12, 0.45, abs(sampleValue.w - history.w));
        if (isfinite(keep)) result.w = lerp(sampleValue.w, history.w, keep * (1.0 - 0.55 * edge));
    }
    if (!(flags & (FlagDiffuseGI | FlagEmissive | FlagProbes)) || trust <= 0.0) return result;

    // LightingPixel rotates through a 2x2 quad. Reproject onto the previous
    // sample lattice instead of snapping indirect light to a different cell.
    const uint oldFrame = frame - 1u;
    const float2 offset = float2(oldFrame & 1u, (oldFrame >> 1u) & 1u);
    const float2 coord = (projected - 0.5 - offset) * 0.5;
    float secondMoment = 0.0;
    const int2 base = int2(floor(coord));
    const float2 f = frac(coord);
    float3 sum = 0.0;
    float4 shortSum = 0.0;
    float shortWeight = 0.0;
    float3 positiveSum = 0.0;
    float weight = 0.0;
    const bool reuseTaps = !(disabledOptimizations & 134217728u);
    [unroll]
    for (int i = 0; i < 4; ++i)
    {
        const int2 corner = int2(i & 1, i >> 1);
        const int2 at = base + corner;
        if (any(at < 0) || any(at * 2 >= int2(renderSize))) continue;
        // The nearest shadow sample often coincides with one GI corner.
        // Match the integer address, including after jitter and motion.
        const bool sameTap = reuseTaps && all(at == tap);
        float4 g = guide;
        [branch] if (!sameTap) g = previousSurface[at];
        if (g.z <= 0.0 || abs(g.z - prev.w) > depthLimit) continue;
        const float alignment = smoothstep(0.86, 0.98, dot(UnpackOctNormal(g.xy), n));
        const float reactive = abs(abs(g.w) - luma) / max(0.04, max(abs(g.w), luma));
        const float2 w = lerp(1.0 - f, f, float2(corner));
        const float k = w.x * w.y * alignment * (1.0 - smoothstep(0.12, 0.55, reactive));
        [branch] if (reuseTaps && k == 0.0) continue;
        float3 rgb = history.rgb;
        [branch] if (!sameTap) rgb = previousLighting[at].rgb;
        if (!all(isfinite(rgb))) continue;
        sum += rgb * k;
        if (passOptions.y)
        {
            float4 recent = oldFastLighting[at];
            if (recent.a >= 0.0 && all(isfinite(recent)))
            {
                shortSum += recent * k;
                shortWeight += k;
            }
        }
        // A fill subtraction in one channel must not raise the outlier
        // threshold for unrelated positive light in the other channels.
        const float3 positive = max(rgb, 0.0);
        positiveSum += positive * k;
        secondMoment += dot(positive, positive) * k;
        weight += k;
    }
    const float confidence = trust * smoothstep(0.25, 0.85, weight);
    const float keepGI = confidence * lerp(0.94, 0.46, smoothstep(1.5, 14.0, velocity));
    if (weight > 0.25 && isfinite(keepGI))
    {
        const float3 prior = sum / weight;
        // A signed direct-light correction can follow a moving shadow on
        // otherwise stationary pavement. Do not retain it for the full GI history.
        const float3 persistence = min(keepGI, 0.72 + 0.28 * step(0.0, min(prior, sampleValue.rgb)));
        const float3 mean = positiveSum / weight;
        const float deviation = sqrt(max(0.0, secondMoment / weight - dot(mean, mean)));
        const float peak = RadiancePeak(mean);
        const float headroom = 0.18 + 3.0 * peak + 4.0 * deviation;
        const float ceiling = peak + headroom * (0.06 / max(0.06, 1.0 - keepGI));
        const float3 incoming = max(sampleValue.rgb, 0.0);
        const float3 bounded = LimitRadiance(incoming, ceiling);
        const float3 incident = min(sampleValue.rgb, 0.0) +
            lerp(incoming, bounded, smoothstep(0.25, 0.85, confidence));
        float3 retained = prior;
        float response = 0.0;
        if (passOptions.y && shortWeight > 0.25)
        {
            // Short mean and noise use the same validated subpixel taps as
            // the slow estimate. Bound the innovation so a moving edge cannot
            // immediately enlarge the interval meant to detect it.
            float4 recent = shortSum / shortWeight;
            float3 delta = clamp(incident, -64.0, 64.0) - recent.rgb;
            float rate = lerp(0.125, 0.5, 1.0 - confidence);
            float3 fast = recent.rgb + rate * delta;
            float floorNoise = 0.006 + 0.04 * RadiancePeak(abs(fast));
            float variance = lerp(recent.w, min(dot(delta,delta) / 3.0,
                2.0 * recent.w + 4.0 * floorNoise * floorNoise), rate);
            fastSample = float4(fast, min(variance, 4096.0));
            float band = floorNoise + 1.6 * sqrt(max(variance, 0.0));
            float3 difference = prior - fast;
            float ratio = RadiancePeak(abs(difference)) / band;
            retained = fast + difference / max(1.0, ratio);
            response = smoothstep(1.0, 3.0, ratio);
        }
        result.rgb = lerp(incident, retained, persistence * (1.0 - 0.65 * response));
    }
    return result;
}

// One sample on a disk perpendicular to the light direction. Penumbra width
// grows with the distance between the blocker and receiver.
float3 LightDisk(float3 dir, inout uint state)
{
    const float3 tangent = normalize(cross(abs(dir.z) < 0.95 ? float3(0,0,1) : float3(0,1,0), dir));
    const float phi = Random(state) * 6.2831853;
    return (tangent * cos(phi) + cross(dir, tangent) * sin(phi)) * sqrt(Random(state));
}

// A single jittered visibility test multiplies the whole HDR pixel, including
// reflections. Use the lamp centre so a static receiver has stable visibility.
float BlockedPower(float3 origin, float3 target, float power)
{
    if (power < 0.002) return 0.0;
    const float3 delta = target - origin;
    const float distance = length(delta);
    if (distance <= 0.4) return 0.0;
    return TraceShadowAny(origin, delta / distance, distance - 0.35) ? power : 0.0;
}

// Even texels hold two lamp hints, odd texels one full-width sun hint.
RWTexture2D<uint> shadowBlockers : register(u30);

bool InsideShadowFace(float3 s, float3 e1, float3 e2, float3 q, float3 dir, float det, float limit, out float t)
{
    float3 h = cross(s,e1);
    float3 uvT = float3(dot(s,q),dot(h,dir),dot(h,e2))/det;
    t = uvT.z;
    // Leave grazing rays, shared edges and endpoints to hardware.
    return all(uvT.xy > 0.01) && uvT.x+uvT.y < 0.99 && uvT.z > 0.055 && uvT.z < limit-0.015;
}

// The key is only a hint. Test a real, currently opaque triangle against
// this frame's finite segment. Even a reused instance index is safe because
// both geometry and transform come from the current TLAS metadata.
bool OccludesSpan(uint key, float3 origin, float3 dir, float limit,
    bool checkEnd, float3 endOrigin, out bool coversSpan, out float distanceHit)
{
    distanceHit = limit;
    coversSpan = false;
    if (!key || (key-1u)/4u >= sceneInstanceCount) return false;
    uint address = ((key-1u)/4u) * MetaStride;
    uint offset = instanceMeta.Load(address+MetaBlockerInfo) >> 1u;
    if (!offset) return false;
    uint p = (offset + ((key-1u)&3u)*9u) * 4u;
    float3 a = asfloat(surfaceUvs.Load3(p));
    float3 b = asfloat(surfaceUvs.Load3(p+12u));
    float3 c = asfloat(surfaceUvs.Load3(p+24u));
    float3x4 m = float3x4(asfloat(instanceMeta.Load4(address+MetaCurrent)),
        asfloat(instanceMeta.Load4(address+MetaCurrent+16u)),asfloat(instanceMeta.Load4(address+MetaCurrent+32u)));
    float3 e1 = mul(m,float4(b-a,0)), e2 = mul(m,float4(c-a,0));
    float3 q = cross(dir,e2);
    float det = dot(e1,q);
    if (det*det < max(1e-10,0.000225*dot(e1,e1)*dot(e2,e2))) return false;
    float3 vertex = mul(m,float4(a,1));
    if (!InsideShadowFace(origin-vertex,e1,e2,q,dir,det,limit,distanceHit)) return false;
    float unused;
    TrackBlocker((key-1u)/4u);
    if (checkEnd) coversSpan = InsideShadowFace(endOrigin-vertex,e1,e2,q,dir,det,limit,unused);
    return true;
}

bool OccludesSegment(uint key, float3 origin, float3 dir, float limit)
{
    bool unused;
    float t;
    return OccludesSpan(key,origin,dir,limit,false,origin,unused,t);
}

// The sun has a fixed direction and reach throughout this column. The
// barycentrics and intersection distance are affine in the ray origin.
// Two interior hits on the same opaque face certify the interval between
// them, even though the depth slices are spaced quadratically.
bool FogSunBlocked(float3 p, float3 view, float limit, uint k, uint slices,
    inout uint hint, inout uint coveredThrough)
{
    if (disabledOptimizations & 16384u) return TraceShadowAny(p,sunDirection,limit);
    CountEvent(42);
    if (k <= coveredThrough)
    {
        CountEvent(43);
        return true;
    }
    if (hint)
    {
        uint last = min(k + 3u,slices);
        float start = 96.0 * float((last-1u)*(last-1u)) / float(slices*slices);
        float endDistance = 96.0 * float(last*last) / float(slices*slices);
        float3 endOrigin = EyePosition() + view * (0.5 * (start + endDistance));
        bool covered;
        float spanDistance;
        if (OccludesSpan(hint,p,sunDirection,limit,last > k,endOrigin,covered,spanDistance))
        {
            if (covered) coveredThrough = last;
            CountEvent(43);
            return true;
        }
    }
    bool building;
    return QueryBlocker(p,sunDirection,limit,building,hint);
}

bool LocalShadowSegment(inout uint key, float3 origin, float3 dir, float limit)
{
    if (blockerCount)
    {
        CountEvent(40);
        if (OccludesSegment(key,origin,dir,limit))
        {
            CountEvent(41);
            return true;
        }
    }
    // Share one inline ray query across both modes.
    bool building;
    return QueryBlocker(origin,dir,limit,building,key);
}

bool SunShadowSegment(uint2 cell, float3 origin, float3 dir, float limit, out bool building)
{
    const uint2 slot = uint2(cell.x * 2u + 1u, cell.y);
    // Previous visibility alone never proves a hit here. The jittered sun
    // segment must cross a current opaque face, even after camera motion.
    CountEvent(44);
    uint hint = 0u;
    if (blockerCount && reuseBlockers)
    {
        hint = shadowBlockers[slot];
        if (OccludesSegment(hint, origin, dir, limit))
        {
            CountEvent(45);
            building = (instanceMeta.Load(((hint - 1u) / 4u) * MetaStride + MetaBlockerInfo) & 1u) != 0u;
            return true;
        }
    }
    // A disoccluded receiver can borrow a wall from the reflection pass.
    // Revalidate against current geometry even for a retained static cluster.
    uint cluster = blockerCount ? ClusterOffset(origin) : 0u;
    if (cluster)
    {
        uint sharedKey;
        InterlockedOr(sharedLightGrid[cluster+7u],0u,sharedKey);
        if (sharedKey != hint && OccludesSegment(sharedKey,origin,dir,limit))
        {
            CountEvent(45);
            building = (instanceMeta.Load(((sharedKey-1u)/4u)*MetaStride+MetaBlockerInfo) & 1u) != 0u;
            shadowBlockers[slot] = sharedKey;
            return true;
        }
    }
    const bool useWorld = blockerCount && gridState && !(qualityFlags & 4194304u);
    const uint worldSlot = SunHintIndex(origin);
    uint cached = 0u;
    if (useWorld)
    {
        InterlockedOr(sharedLightGrid[worldSlot], 0u, cached);
        if (cached != hint && OccludesSegment(cached, origin, dir, limit))
        {
            building = (instanceMeta.Load(((cached-1u)/4u)*MetaStride+MetaBlockerInfo) & 1u) != 0u;
            shadowBlockers[slot] = cached;
            CountEvent(45);
            CountEvent(61);
            return true;
        }
    }
    uint key;
    bool blocked = QueryBlocker(origin, dir, limit, building, key);
    if (useWorld && building && key && cached != key)
    {
        uint unused;
        InterlockedCompareExchange(sharedLightGrid[worldSlot], cached, key, unused);
    }
    if (cluster && building && key)
    {
        uint unused;
        InterlockedCompareExchange(sharedLightGrid[cluster+7u],0u,key,unused);
    }
    if (blockerCount) shadowBlockers[slot] = key;
    return blocked;
}

float CachedShadow(inout uint key, float3 origin, float3 target, float power)
{
    float3 delta = target-origin;
    float dist = length(delta);
    if (dist <= 0.4) return 0.0;
    bool blocked = LocalShadowSegment(key,origin,delta/dist,dist-0.35);
    if (key > 65535u) key = 0u;
    return blocked ? power : 0.0;
}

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
SamplerState fogSampler : register(s0);
RWTexture2D<uint> reservoirs : register(u18);
RWTexture2D<uint> oldReservoirs : register(u19);

// Compact the existing update set before tracing. With 75% history reuse,
// six serial traces per surviving lane would leave most lanes idle.
// Shared root constant. Probe updates use a level, queued camera passes
// use the batch index. Each consumer is bound explicitly by the host.
cbuffer DispatchIndex : register(b3) { uint dispatchIndex; };
groupshared float probeDepths[64*6];
groupshared uint probeCount;
groupshared uint probeJobs[64];
groupshared float probeMoments[384];

[numthreads(8,8,1)]
void UpdateProbes(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex)
{
    if (lane == 0u) probeCount = 0u;
    GroupMemoryBarrierWithGroupSync();
    const uint level = (giMode & RasterIndependent) ? dispatchIndex+(id.z >> 3u) : 1u;
    id.z &= 7u;
    const float spacing = ProbeSpacing(level);
    const int3 tag = ProbeBase(level) + int3(id);
    const uint2 address = ProbeAddress(tag,level);
    const float4 tagValue = ProbeTag(tag,level);
    bool valid = false;
    // An 11-bit stamp is exact in FP16. A collision only delays refresh.
    float epoch = float(Hash(ScreenSlot(float3(tag)*spacing,0u)) & 2047u);
    float previousEpoch = epoch;
    float nearest = 0.0;
    if (probeHistory)
    {
        float4 oldTag = probeAtlas[address];
        valid = all(oldTag == tagValue);
        previousEpoch = probeAtlas[address+uint2(7,0)].w;
        nearest = probeAtlas[address+uint2(8,0)].w;
    }
    bool changed = previousEpoch != epoch;
    uint state = Hash(1u + address.x + address.y * 144u + frame * 0x9e3779b9u);
    // Give near-field probes more updates at the same expected budget.
    // The central 8x8x4 cells are exactly one eighth of the grid.
    bool nearEye = all(id.xy >= 4u) && all(id.xy < 12u) && id.z >= 2u && id.z < 6u;
    float skipRate = (flags & FlagAdaptive) ? (nearEye ? 0.40 : 0.80) : 0.75;
    // At most 512 scheduled cells per frame on average (256/64/64/128).
    // Empty half-metre cells retain their history four times longer.
    uint phase = id.x*3u + id.y*5u + id.z*7u + frame;
    bool sparse = level == 3u && valid && nearest > 1.25 && !changed;
    uint period = level == 0u ? 8u : (level == 3u ? (sparse ? 64u : 16u) : 32u);
    bool scheduled = (phase & (period-1u)) == 0u;
    bool update = !valid || ((giMode & RasterIndependent) ? scheduled : Random(state) >= skipRate * budgetPressure);
    // Transfer slots from unchanged probes to changed neighbours. Keep
    // newly exposed cells and the exact per-wave ray budget even in traffic.
    if ((flags & FlagAdaptive) && budgetPressure > 0.0)
    {
        // Periodically protect each unchanged cell from starvation.
        bool donate = valid && update && !changed && ((lane + frame) & 3u) != 0u;
        bool request = valid && !update && changed;
        uint transfers = min(WaveActiveCountBits(donate),WaveActiveCountBits(request));
        uint donorRank = WavePrefixCountBits(donate);
        uint requestRank = WavePrefixCountBits(request);
        if (donate && donorRank < transfers) update = false;
        if (request && requestRank < transfers) update = true;
    }
    nextProbeAtlas[address] = tagValue;
    if (update)
    {
        // Reserve one contiguous run per active wave, including partial waves.
        const uint lanes = WaveActiveCountBits(true);
        uint start = 0u;
        if (WaveIsFirstLane()) InterlockedAdd(probeCount, lanes, start);
        const uint slot = WaveReadLaneFirst(start) + WavePrefixCountBits(true);
        probeJobs[slot] = lane | (valid ? 64u : 0u) | (changed ? 128u : 0u);
    }
    else
    {
        [unroll] for (uint j = 1u; j <= 8u; ++j)
            nextProbeAtlas[address + uint2(j,0)] = probeAtlas[address + uint2(j,0)];
    }
    GroupMemoryBarrierWithGroupSync();
    // Trace neighbouring cells in the same hemisphere together. The
    // sample key and atlas destination still depend only on cell and axis.
    const uint count = probeCount;
    [loop]
    for (uint job = lane; job < count * 6u; job += 64u)
    {
        const uint k = job / count;
        const uint item = probeJobs[job - k * count];
        const bool keep = (item & 64u) != 0u;
        const int3 cell = ProbeBase(level) + int3((id.xy & ~7u) + uint2(item & 7u, (item >> 3u) & 7u), id.z);
        const uint2 base = ProbeAddress(cell,level);
        const float3 origin = float3(cell) * spacing;
        const float3 axis = k < 2u ? float3(1,0,0) : (k < 4u ? float3(0,1,0) : float3(0,0,1));
        RayDesc ray;
        ray.Origin = origin;
        ray.Direction = DiffuseDirection((k & 1u) ? -axis : axis, DiffuseSample(base.x + base.y * 144u + k));
        ray.TMin = 0.04;
        ray.TMax = max(16.0,spacing*8.0);
        HitInfo hit;
        float3 incident = lerp(skyHorizonColor, skyZenithColor, saturate(ray.Direction.z)) * saturate(ray.Direction.z);
        float d = ray.TMax;
        if (TraceMaterial(ray, RAY_FLAG_NONE, true, hit))
        {
            d = hit.t;
            LightEvalOptions probe = SurfaceLightOptions();
            probe.probePass = true;
            incident = RebuiltLight(hit, origin + ray.Direction * d, -ray.Direction, probe);
        }
        else
        {
            float3 sky;
            if (HostSky(ray.Direction,sky)) incident = sky*saturate(ray.Direction.z);
        }
        const uint2 at = base + uint2(k + 1u, 0);
        float4 value = float4(LimitRadiance(max(incident, 0.0), 2.0), d);
        if (!all(isfinite(value))) value = 0.0;
        float moment = value.w*value.w;
        if (keep)
        {
            const float4 old = probeAtlas[at];
            float blend = (item & 128u) ? 0.22 : (abs(old.w - d) > spacing ? 0.16 : 0.08);
            value = lerp(old,value,blend);
            moment = lerp(probeAtlas[base+uint2(7u+k/3u,0)][k%3u],moment,blend);
        }
        nextProbeAtlas[at] = value;
        probeMoments[(item&63u)*6u+k] = moment;
        probeDepths[(item&63u)*6u+k] = d;
    }
    GroupMemoryBarrierWithGroupSync();
    if (update)
    {
        uint j = lane*6u;
        nextProbeAtlas[address+uint2(7,0)] = float4(probeMoments[j],probeMoments[j+1],probeMoments[j+2],epoch);
        float closest = probeDepths[j];
        [unroll] for (uint axis=1u;axis<6u;++axis) closest = min(closest,probeDepths[j+axis]);
        if (valid && !changed) closest = min(closest,nearest+0.25);
        nextProbeAtlas[address+uint2(8,0)] = float4(probeMoments[j+3],probeMoments[j+4],probeMoments[j+5],closest);
    }
}

float3 ProbeLight(float3 position, float3 normal, bool tetra)
{
    if (!probeHistory) return 0.0;
    const uint level = ProbeLevel(position);
    const float spacing = ProbeSpacing(level);
    const float3 coord = (position + normal * 0.15) / spacing;
    const int3 low = int3(floor(coord));
    const float3 fraction = frac(coord);
    const int3 begin = ProbeBase(level);
    const float3 edge = min(coord - float3(begin), float3(begin + int3(15,15,7)) - coord);
    const float fade = saturate(min(edge.x, min(edge.y, edge.z)));
    if (fade <= 0.0) return 0.0;
    float3 sum = 0.0;
    float weights = 0.0;
    bool checkedSegment = false;
    // The ordered fractions select one of six tetrahedra in this cell.
    // The four weights sum to one and agree on every shared boundary.
    // Probe tags and depth moments are checked for every selected corner.
    float3 f = fraction;
    uint3 axes = uint3(1u,2u,4u);
    if (tetra) SortCacheAxes(f,axes);
    uint4 simplex = uint4(0u,axes.x,axes.x | axes.y,7u);
    float4 bary = float4(1.0-f.x,f.x-f.y,f.y-f.z,f.z);
    [loop]
    for (uint k = 0; k < (tetra ? 4u : 8u); ++k)
    {
        uint bits = tetra ? simplex[k&3u] : k;
        const int3 corner = int3(bits & 1u, (bits >> 1u) & 1u, bits >> 2u);
        const int3 cell = low + corner;
        const float3 tri = lerp(1.0 - fraction, fraction, float3(corner));
        const float probeWeight = tetra ? bary[k&3u] : tri.x * tri.y * tri.z;
        const float3 delta = float3(cell) * spacing - position;
        const float dist = max(0.01, length(delta));
        const float3 dir = delta / dist;
        const uint2 base = ProbeAddress(cell,level);
        const float3 a = abs(dir);
        const uint face = a.x > max(a.y,a.z) ? (dir.x > 0 ? 2u : 1u) :
            (a.y > a.z ? (dir.y > 0 ? 4u : 3u) : (dir.z > 0 ? 6u : 5u));
        // Reject only exact zero weights before fetching the directional lobes.
        const float facing = probeWeight * saturate(0.35 + dot(dir,normal));
        [branch] if (facing == 0.0) continue;
        if (any(probeAtlas[base] != ProbeTag(cell,level))) continue;
        float visibility = ProbeVisibility(base,face,dist,spacing);
        const float w = facing * visibility;
        [branch] if (w == 0.0) continue;
        // Test at most one ambiguous, significant corner at a nearby wall.
        [branch] if (level==3u && !checkedSegment && facing>0.20 && visibility>0.02 &&
            dist>0.12 && (visibility<0.98 || probeAtlas[base+uint2(8,0)].w<dist))
        {
            checkedSegment = true;
            bool building;
            uint key;
            SamplingEvent(18u);
            if (QueryBlocker(position,dir,dist-0.03,building,key,0.035))
            {
                SamplingEvent(19u);
                continue;
            }
        }
        const float3 n2 = normal * normal;
        sum += w * (n2.x * probeAtlas[base + uint2(normal.x < 0 ? 2 : 1,0)].rgb +
                    n2.y * probeAtlas[base + uint2(normal.y < 0 ? 4 : 3,0)].rgb +
                    n2.z * probeAtlas[base + uint2(normal.z < 0 ? 6 : 5,0)].rgb);
        weights += w;
    }
    return sum * (fade / max(0.08, weights));
}

// Front-to-back atmospheric scattering. A column has 32 quadratic distance
// intervals and a clear boundary at the eye. All lights share the scene grid.
[numthreads(8,8,1)]
void IntegrateFog(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= 160u || id.y >= 90u) return;
    bool valid;
    const float3 view = UnprojectRelative((float2(id.xy) + 0.5) * float2(renderSize) / float2(160,90) + jitter, 0.0, valid);
    const float3 dir = valid ? normalize(view) : float3(0,0,1);
    float4 integral = float4(0,0,0,1);
    fogOutput[uint3(id.xy,0u)] = integral;
    uint sunHint = 0u, lampHint = 0u, coveredThrough = 0u;
    float lastVisibility = -1.0;
    const float sunLimit = min(maxRayDistance,120.0);
    const float3 sunlight = sunColor * sunIntensity * FogSunPhase(dot(dir,sunDirection));
    uint seed = Hash(1u + id.x + id.y * 160u + frame * 0x9e3779b9u);
    float start = 0.0;
    const uint slices = 32u - 4u * uint(round(4.0 * saturate(budgetPressure)));
    [loop]
    for (uint k = 1u; k <= slices; ++k)
    {
        const float endDistance = 96.0 * float(k*k) / float(slices*slices);
        const float3 p = EyePosition() + dir * (0.5 * (start + endDistance));
        const float2 weights = AirWeights(p,endDistance - start);
        float visibility = 0.0;
        if (sunIntensity > 0.0)
        {
            visibility = FogSunBlocked(p,dir,sunLimit,k,slices,sunHint,coveredThrough) ? 0.0 : 1.0;
            // Refine a shaft boundary inside the entering half of this
            // interval. Keep the centre test for detecting the next edge.
            float centreVisibility = visibility;
            if (!(qualityFlags & 1073741824u) && lastVisibility >= 0.0 && visibility != lastVisibility &&
                endDistance-start > 0.6 && budgetPressure < 0.6 && weights.y > 0.0)
            {
                float3 early = p - dir*(0.25*(endDistance-start));
                float earlyVisibility = TraceShadowAny(early,sunDirection,sunLimit) ? 0.0 : 1.0;
                visibility = lerp(visibility,earlyVisibility,0.375);
            }
            lastVisibility = centreVisibility;
        }
        float3 lamp;
        if (fogCache)
        {
            uint2 meta;
            uint4 history;
            bool hasHistory;
            float3 scattered;
            lamp = SampleFogLights(p,seed,lampHint,meta,history,hasHistory,scattered);
            if (!(meta.x & 0x8000u)) lamp += scattered;
            lamp += FogSign(p);
            if (probeHistory && endDistance < 32.0)
                lamp += 0.08 * (1.0 - smoothstep(20.0,32.0,endDistance)) * CachedBounce(p,-dir);
            // A sign can light a cell without an ordinary lamp reservoir.
            // Empty cells and flash-only cells never consume history.
            if (meta.x == 0u && any(lamp > 0.0))
            {
                uint3 cell;
                hasHistory = ReadFogHistory(p,cell,history);
            }
            if (hasHistory && !((history.z | meta.x) & 0x8000u) && any(lamp > 0.0))
            {
                float3 old = FogIncident(history).rgb;
                float change = abs(RadiancePeak(lamp)-RadiancePeak(old)) / max(0.02,RadiancePeak(lamp));
                lamp = lerp(lamp,old,0.75 * (1.0 - smoothstep(0.15,0.65,change)));
            }
            fogCells[FogAddress(id.xy,k-1u)] = uint4(PackFogIncident(lamp,visibility),meta);
            lamp *= FogLocalPhase(dir,meta.y >> 16u);
        }
        else lamp = FogLamp(p,lampHint,true);
        float3 sun = 0.0;
        if (visibility > 0.0) sun = sunlight * (visibility * FogSunTransmission(p) * CloudShadowAt(p));
        float3 scatter = ambientColor * ambientScale + lamp + sun;
        integral.rgb += integral.a * (weights.x * LimitRadiance(scatter, 4.0) + BeamScatter(lamp,sun,weights.y));
        integral.a *= 1.0 - weights.x;
        fogOutput[uint3(id.xy,k)] = integral;
        start = endDistance;
    }
    // Guard the last active slice against interpolation into old data.
    if (slices < 32u) fogOutput[uint3(id.xy,slices+1u)] = integral;
}

float4 FogAt(uint2 pixel, float distanceToEye)
{
    const float2 xy = clamp((float2(pixel) + 0.5) * float2(160,90) / float2(renderSize) - 0.5, 0.0, float2(159,89));
    const uint slices = 32u - 4u * uint(round(4.0 * saturate(budgetPressure)));
    const float z = sqrt(saturate(distanceToEye / 96.0)) * float(slices);
    [branch]
    if (!(disabledOptimizations & 32768u))
        return fogVolume.SampleLevel(fogSampler,(float3(xy,z)+0.5)/float3(160,90,33),0.0);
    const uint slice = min(slices - 1u, uint(z));
    const uint2 a = uint2(xy), b = min(a + 1u, uint2(159,89));
    const float2 f = frac(xy);
    float4 sum = 0.0;
    [unroll]
    for (uint k = 0; k < 2; ++k)
    {
        const uint layer = slice + k;
        const float4 top = lerp(fogVolume.Load(int4(a.x,a.y,layer,0)),fogVolume.Load(int4(b.x,a.y,layer,0)),f.x);
        const float4 bottom = lerp(fogVolume.Load(int4(a.x,b.y,layer,0)),fogVolume.Load(int4(b.x,b.y,layer,0)),f.x);
        sum += lerp(top,bottom,f.y) * (k == 0 ? 1.0 - (z - slice) : z - slice);
    }
    return sum;
}

// The previous buffer uses last frame's ranking. Zero decodes to UINT_MAX.
uint CurrentLightIndex(uint oldIndex)
{
    const uint pair = previousToCurrent[oldIndex >> 3u][(oldIndex >> 1u) & 3u];
    return ((pair >> ((oldIndex & 1u) * 16u)) & 0xffffu) - 1u;
}

float LampPower(LocalLight lamp, float3 position, float3 n)
{
    if (lamp.flags & LightFlagFill) return 0.0;
    const float3 delta = lamp.position - position;
    const float d2 = dot(delta,delta);
    const float range = 1.0 - d2 * lamp.inverseRadius * lamp.inverseRadius;
    if (range <= 0.0 || d2 <= 0.16) return 0.0;
    return max(0.0, RadiancePeak(lamp.color) * DirectAttenuation(lamp,n,delta * rsqrt(d2),RangeAttenuation(lamp, range)));
}

// One stratified rectangle sample determines the incident direction, projected
// solid angle, texture colour and visibility. Two overlapping lamps share four rays.
float4 SamplePane(WindowEmitter pane, float3 origin, float3 n, uint seed, bool split)
{
    const float width = length(pane.axis);
    const float2 lateral = float2(-pane.axis.y,pane.axis.x) / width;
    const float area = 4.0 * width * pane.halfHeight;
    const float2 corner = UnpackHalf2(pane.cornerUV);
    const float2 du = UnpackHalf2(pane.acrossUV) - corner;
    const float2 dv = UnpackHalf2(pane.verticalUV) - corner;
    // Keep the hint local to this rectangle. A new direction must still
    // intersect an opaque triangle before its own endpoint.
    uint hint = 0u;
    float4 sum = 0.0;
    [loop]
    for (uint k = 0; k < (split ? 2u : 4u); ++k)
    {
        float2 q = float2(k & 1u,k >> 1u) - 0.5;
        if (split) q.y = 0.0;
        if (flags & FlagLightingHistory)
        {
            q.x += (Random(seed) - 0.5) * 0.8;
            q.y += (Random(seed) - 0.5) * (split ? 1.6 : 0.8);
        }
        const float3 delta = pane.center - origin + float3(pane.axis*q.x,pane.halfHeight*q.y);
        const float dist = length(delta);
        if (dist <= 0.15 || dist >= 8.0) continue;
        const float3 dir = delta / dist;
        const float cosine = saturate(dot(n,dir)) * abs(dot(dir.xy,lateral));
        if (cosine <= 0.001) continue;
        // Emissive transport needs visibility even with native lamp shadows disabled.
        if (LocalShadowSegment(hint,origin,dir,dist - 0.12))
        {
            sum.w += 1.0; // visibility-only fallback during the distance transition
            continue;
        }
        const float2 uv = corner + du*(0.5 + 0.5*q.x) + dv*(0.5 + 0.5*q.y*pane.verticalSign);
        const float4 texel = SampleTextureRGBA(pane.slot,uv);
        const float weight = cosine * area / (3.141593*dist*dist + area*0.25);
        sum.rgb += texel.rgb * texel.a * weight * (1.0 - smoothstep(5.0,8.0,dist));
    }
    return sum * (split ? 0.5 : 0.25);
}

// A native fill is optional. Estimate direct irradiance from the visible
// rectangle even when the diffuse GI ray misses it or stops at its backing.
float3 WindowLight(float3 origin, float3 n, uint seed, uint covered)
{
    const int2 cell = int2(floor((origin.xy - gridOrigin.xy) / 24.0));
    if (any(cell < 0) || any(cell >= 16)) return 0.0;
    const uint index = cell.y * 16 + cell.x;
    uint mask = windowMasks[index >> 2u][index & 3u] & 0xffffu & ~covered & HeightWord(origin.z,9u);
    float best = 0.0;
    uint selected = 0u;
    [loop]
    while (mask != 0u)
    {
        const uint j = firstbitlow(mask);
        mask &= mask - 1u;
        const WindowEmitter w = windows[j];
        const float3 d = w.center - origin;
        const float width = length(w.axis);
        const float2 tangent = w.axis / width;
        const float plane = abs(dot(d.xy, float2(-tangent.y, tangent.x)));
        if (plane < 0.12 || plane >= 8.0) continue;
        const float2 excess = max(abs(float2(dot(d.xy,tangent),d.z)) - float2(width,w.halfHeight), 0.0);
        const float nearestSq = plane*plane + dot(excess,excess);
        if (nearestSq >= 64.0) continue;
        const float area = 4.0 * width * w.halfHeight;
        const float facing = dot(n,d) + abs(dot(n.xy,w.axis)) + abs(n.z)*w.halfHeight;
        const float score = saturate(facing * rsqrt(nearestSq)) * min(w.strength, 8.0) *
            area / (area + nearestSq) * (1.0 - nearestSq / 64.0);
        if (score > best) { best = score; selected = j; }
    }
    if (best < 0.002) return 0.0;
    const WindowEmitter pane = windows[selected];
    return LimitRadiance(SamplePane(pane, origin, n, seed, false).rgb * min(pane.strength, 8.0), 1.5);
}

// Keep the range of the native fill already in the HDR buffer. Its bulb can
// be metres out over the pavement, so use the pane for both facing and rays.
float WindowPower(LocalLight lamp, float3 position, float3 n)
{
    const float3 toBulb = lamp.position - position;
    const float range = 1.0 - dot(toBulb, toBulb) * lamp.inverseRadius * lamp.inverseRadius;
    if (lamp.flags & LightFlagOutdoorFill)
    {
        const float cosine = dot(n,toBulb) * rsqrt(max(0.01,dot(toBulb,toBulb)));
        return RadiancePeak(lamp.color) * PointFillAttenuation(range, cosine);
    }
    const float3 toPane = lamp.direction - position;
    if (range <= 0.0 || dot(n, toPane) <= 0.0) return 0.0;
    const float2 normal = normalize(float2(-lamp.innerCos, lamp.outerCos));
    const float side = -dot(toPane.xy, normal);
    const float sourceSide = dot(lamp.position.xy - lamp.direction.xy, normal);
    if (abs(side) < 0.12 || (abs(sourceSide) > 0.2 && side * sourceSide < 0.0)) return 0.0;
    const float wrap = saturate(dot(n, normalize(toPane)) * 0.5 + 0.5);
    return RadiancePeak(lamp.color) * RangeAttenuation(lamp, range) * wrap * wrap * 0.5;
}

float WindowOcclusion(LocalLight lamp, float3 origin, float3 n, uint seed, bool split)
{
    // Sample a compact patch in the glass plane. Full-pane emission is
    // integrated separately by WindowLight. Never offset towards the bulb.
    const float2 axis = float2(lamp.outerCos, lamp.innerCos);
    const float2 halfAxis = axis * min(1.0, 0.18 / max(length(axis), 0.001));
    const float halfHeight = min(lamp.pad.x, 0.18);
    uint hint = 0u;
    float blocked = 0.0;
    [loop]
    for (uint i = 0; i < (split ? 2u : 4u); ++i)
    {
        // For two sources, stratify horizontally and sample the full height.
        float2 uv = float2(i & 1u, i >> 1u) - 0.5;
        if (split) uv.y = 0.0;
        if (flags & FlagLightingHistory)
        {
            uv.x += Random(seed) - 0.5;
            uv.y += (Random(seed) - 0.5) * (split ? 2.0 : 1.0);
        }
        const float3 target = lamp.direction + float3(halfAxis * uv.x, halfHeight * uv.y);
        const float3 delta = target - origin;
        const float dist = length(delta);
        if (dist <= 0.2 || dot(n, delta) <= 0.0) continue;
        if (LocalShadowSegment(hint, origin, delta / dist, dist - 0.12)) blocked += split ? 0.5 : 0.25;
    }
    return blocked;
}

struct StorefrontLighting
{
    float shadow;
    float3 nativeFill;
    float3 absorption;
    float3 area;
    uint covered;
};

// Replace only the diffuse term of a drawn exterior filler with a resident
// textured rectangle. Other fills retain the visibility-only correction.
void EvaluateStorefront(LocalLight lamp, float power, float3 position, float3 origin, float3 n,
    uint seed, bool split, inout StorefrontLighting result)
{
    if (lamp.flags & LightFlagOutdoorFill)
    {
        // The game already shaded this pixel. Remove only the occluded
        // fraction and keep the same two-light budget as the panel path.
        const float3 delta = lamp.position - origin;
        const float dist = length(delta);
        if (dist > 0.4)
        {
            float3 dir = delta / dist;
            if (flags & FlagLightingHistory)
                dir = normalize(delta + LampRadius(lamp) * LightDisk(dir,seed));
            if (TraceShadowAny(origin,dir,dist-0.15))
                result.shadow += power * ((lamp.flags & LightFlagDxrContact) ? 1.0 : 0.72);
        }
        return;
    }
    const uint required = FlagHasDiffuse | FlagEmissive | FlagHasEmissive;
    const uint paneIndex = uint(lamp.pad.y) - 1u;
    if ((flags & required) == required && paneIndex < 16u)
    {
        const WindowEmitter pane = windows[paneIndex];
        const float3 toPane = pane.center - position;
        const float3 toLamp = lamp.position - position;
        const float d2 = dot(toLamp, toLamp);
        // Fade back to shadow-only before the eight metre emitter cutoff.
        const float range = saturate(1.0 - d2 * lamp.inverseRadius * lamp.inverseRadius);
        const float blend = (1.0 - smoothstep(5.0, 7.5, length(toPane))) *
            saturate(pane.strength) * smoothstep(0.0, 0.3, range);
        if (pane.slot != 0u && blend > 0.0)
        {
            const uint2 dimensions = texturePool.Load2((pane.slot - 1u) * 16u + 4u);
            if (all(dimensions > 0u))
            {
                // Approximate deferred_lighting PS11/12's cone-free diffuse lobe.
                // Keep specular, other lamps and the ambient floor in the native frame.
                const float cosine = dot(n, toLamp) * rsqrt(max(d2, 0.01));
                const float3 nativeFill = lamp.color * PointFillAttenuation(range, cosine);
                const float4 irradiance = SamplePane(pane, origin, n, seed, split);
                const float3 emission = irradiance.rgb * min(pane.strength, 8.0);
                const float3 area = LimitRadiance(emission * lamp.color, RadiancePeak(lamp.color));
                result.nativeFill += nativeFill * blend;
                result.area += lerp(LimitRadiance(emission, 1.5), area, blend);
                result.shadow += power * irradiance.w * (1.0 - blend);
                result.covered |= 1u << paneIndex;
                return;
            }
        }
    }
    result.shadow += power * WindowOcclusion(lamp, origin, n, seed, split);
}

// Keep the two dominant lamps out of both the fresh and reused reservoirs.
// Otherwise a visible lamp and an occluded one alternate across adjacent pixels.
float LocalOcclusion(uint2 cell, uint2 pixel, float3 relativePos, float3 n, float3 origin, inout uint state, out StorefrontLighting shop)
{
    shop = (StorefrontLighting)0;
    const float3 position = EyePosition() + relativePos;
    LightIterator iter = BeginSurfaceLights(position,true);
    uint2 best = uint2(0xffffffffu, 0xffffffffu);
    float2 powerPair = 0.0;
    float total = 0.0, chosenPower = 0.0;
    uint chosen = 0, index;
    uint2 windowIndex = 0;
    float2 windowPower = 0.0;
    bool2 reserved = false;
    float windowSum = 0.0;
    [loop]
    while (NextLight(iter,index))
    {
        if (lights[index].flags & LightFlagEmergency) continue;
        if ((flags & FlagLocalShadows) && (lights[index].flags & (LightFlagWindow | LightFlagOutdoorFill)))
        {
            const float fill = WindowPower(lights[index], position, n);
            windowSum += fill;
            if (fill < 0.002) continue;
            // Prefer fills without native contact, but preserve their actual incident power.
            const bool contact = (lights[index].flags & LightFlagDxrContact) != 0;
            if (contact != reserved.x ? contact : fill > windowPower.x)
            {
                reserved = bool2(contact, reserved.x);
                windowIndex = uint2(index, windowIndex.x);
                windowPower = float2(fill, windowPower.x);
            }
            else if (contact != reserved.y ? contact : fill > windowPower.y)
            {
                reserved.y = contact;
                windowIndex.y = index;
                windowPower.y = fill;
            }
            continue;
        }
        float power = LampPower(lights[index], position, n);
        if (power <= 0.0) continue;
        uint candidate = index;
        if (power > powerPair.y)
        {
            candidate = best.y;
            const float displaced = powerPair.y;
            if (power > powerPair.x)
            {
                best = uint2(index, best.x);
                powerPair = float2(power, powerPair.x);
            }
            else
            {
                best.y = index;
                powerPair.y = power;
            }
            power = displaced;
        }
        total += power;
        if ((flags & FlagReservoirs) && power > 0.0 && Random(state) * total < power)
        {
            chosen = candidate;
            chosenPower = power;
        }
    }
    if (powerPair.x < 0.002 && windowPower.x < 0.002) return 0.0;
    const float incident = powerPair.x + powerPair.y + total + windowSum + RadiancePeak(ambientColor) * ambientScale + 0.05;
    // A matched fill can dominate HDR by an order of magnitude. Remove its
    // blocked share separately from the conservative generic lamp correction.
    if (windowPower.x >= 0.002)
    {
        // Keep four rays per receiver even where two shops overlap.
        const bool split = reserved.y || windowPower.y >= max(0.002, 0.05 * windowPower.x);
        EvaluateStorefront(lights[windowIndex.x], windowPower.x, position, origin, n, state, split, shop);
        if (split)
            EvaluateStorefront(lights[windowIndex.y], windowPower.y, position, origin, n, Hash(state), true, shop);
        shop.shadow *= 0.9 / incident;
    }
    float blocked = 0.0;
    uint hints = 0u;
    const uint2 slot = uint2(cell.x * 2u, cell.y);
    if (blockerCount && reuseBlockers) hints = shadowBlockers[slot];
    uint firstHint = hints & 65535u, secondHint = hints >> 16u;
    if (powerPair.x >= 0.002)
    {
        LocalLight lamp = lights[best.x];
        float3 target = lamp.position;
        float3 delta = target - origin;
        float d = length(delta);
        // Keep this sample independent of the reservoir RNG. A finite source
        // produces a widening penumbra as the receiver leaves the blocker.
        if (!(qualityFlags & 8u) && (flags & FlagLightingHistory) && d > 0.6 && budgetPressure < 0.85)
        {
            uint diskSeed = Hash(state ^ 0x31a789d5u);
            float radius = LampRadius(lamp);
            target += LightDisk(delta/d,diskSeed) * radius;
        }
        blocked = CachedShadow(firstHint, origin, target, powerPair.x);
        if (!(qualityFlags & 2u) && blocked == 0.0 && d > 0.6 && d < 20.0 &&
            budgetPressure < 0.65 && powerPair.x > incident * 0.12)
        {
            RayDesc pane;
            pane.Origin = origin;
            pane.Direction = normalize(target-origin);
            pane.TMin = 0.04;
            pane.TMax = length(target-origin)-0.35;
            float3 loss = 1.0 - PaneTransmission(pane,pane.TMax);
            shop.absorption = loss * lamp.color * (0.32 * powerPair.x / max(0.001,RadiancePeak(lamp.color)));
        }
    }
    if (powerPair.y >= 0.002)
    {
        if (disabledOptimizations & 256u)
            blocked += BlockedPower(origin, lights[best.y].position, powerPair.y);
        else
        {
            // A newly selected second lamp may share a nearby wall with
            // the first. Only try it when there is no dedicated candidate.
            if (!secondHint) secondHint = firstHint;
            blocked += CachedShadow(secondHint, origin, lights[best.y].position, powerPair.y);
        }
    }
    if (blockerCount) shadowBlockers[slot] = firstHint | (secondHint << 16u);
    const float scale = 0.45 / incident;
    if (!(flags & FlagReservoirs) || total < 0.002 || chosenPower <= 0.0) return blocked * scale;
    // Keep at most one candidate live through reservoir selection. Only
    // use keys produced by the current pair, never their visibility bits.
    const uint pairHint = powerPair.x >= 0.002 && firstHint ? firstHint :
        (powerPair.y >= 0.002 && !(disabledOptimizations & 256u) ? secondHint : 0u);
    float sum = total;
    uint samples = 1;
    const float4 prev = mul(relativeWorldToPreviousClip, float4(relativePos,1.0));
    if ((flags & FlagHistoryValid) && prev.w > 0.01)
    {
        const int2 center = PreviousCell(PreviousReceiver(pixel, prev));
        const int2 side = (frame & 1u) ? int2(1,0) : int2(0,1);
        [loop]
        for (int j = -1; j <= 1; ++j)
        {
            const int2 tap = center + side * j;
            if (any(tap < 0) || any(tap * 2 >= int2(renderSize))) continue;
            const float4 guide = previousSurface[tap];
            if (guide.z <= 0.0 || abs(guide.z - prev.w) > max(0.05,0.01 * prev.w) ||
                dot(n,UnpackOctNormal(guide.xy)) < 0.92) continue;
            const int2 address = int2(tap.x * 2,tap.y);
            const uint packed = oldReservoirs[address];
            const uint count = min((packed >> 8u) & 255u, j == 0 ? 5u : 1u);
            if (!count) continue;
            CountEvent(16);
            const uint oldIndex = packed & 255u;
            const uint candidate = CurrentLightIndex(oldIndex);
            if (candidate >= lightCount)
            {
                CountEvent(17);
                continue;
            }
            const LocalLight lamp = lights[candidate];
            if ((packed >> 16u) != uint(lamp.pad.y))
            {
                CountEvent(17);
                continue;
            }
            if (any(candidate == best) || (lamp.flags & (LightFlagEmergency | LightFlagFill))) continue;
            // The chosen sample already has its power at this receiver,
            // including when it came from an earlier neighbour.
            const float power = candidate == chosen ? chosenPower : LampPower(lamp,position,n);
            const float oldWeight = asfloat(oldReservoirs[address + int2(1,0)]);
            if (power <= 0.0 || !isfinite(oldWeight) || oldWeight <= 0.0) continue;
            const float weight = min(power * oldWeight, total * 2.0) * float(count);
            CountEvent(18);
            if (candidate != oldIndex) CountEvent(19);
            sum += weight;
            samples += count;
            if (Random(state) * sum < weight)
            {
                chosen = candidate;
                chosenPower = power;
            }
        }
    }
    const uint2 dest = uint2(cell.x * 2u,cell.y);
    const float estimate = sum / float(samples);
    reservoirs[dest] = chosen | (samples << 8u) | (uint(lights[chosen].pad.y) << 16u);
    reservoirs[dest + uint2(1,0)] = asuint(estimate / max(1e-6, chosenPower));
    // LocalShadowSegment checks the actual segment to the selected lamp
    // and falls back to traversal. Keep BlockedPower's energy cutoff.
    const float power = min(total, estimate);
    uint candidateHint = pairHint;
    if (power >= 0.002)
        blocked += CachedShadow(candidateHint, origin, lights[chosen].position, power);
    return blocked * scale;
}

uint2 LightingPixel(uint2 cell)
{
    return min(cell * 2u + uint2(frame & 1u, (frame >> 1) & 1u), renderSize - 1u);
}

// One fresh cosine sample plus reprojected temporal and spatial reservoirs.
// Each path stores a static secondary vertex. Its original projected solid
// angle converts the old proposal to the current receiver's cosine measure.
RWTexture2D<uint> giReservoirs : register(u24);
RWTexture2D<uint> oldGiReservoirs : register(u25);

struct GiPath
{
    float3 position;
    float3 normal;
    float3 radiance;
    float geometry;
    uint age;
    uint tail;
};

static const float GiIncidentLimit = 1.5;
static const float GiBounceGain = 0.32;
static const float MaxGiBounce = GiIncidentLimit * GiBounceGain;

float4 UnpackGiRadiance(uint rg, uint bw)
{
    return f16tof32(uint4(rg & 65535u, rg >> 16u, bw & 65535u, bw >> 16u));
}

// Direct emission is never in the reservoir. Drop the cached bounce
// only if it could itself exceed the local bound.
void RejectGiOutlier(uint2 cell, float limit)
{
    if (!giMode || limit >= MaxGiBounce) return;
    const uint2 dest = cell * uint2(4,2);
    const uint2 tagAt = dest + uint2(3,0);
    if ((giReservoirs[tagAt] >> 24u) == 0u) return;
    const float4 bounce = UnpackGiRadiance(giReservoirs[dest + uint2(0,1)], giReservoirs[dest + uint2(1,1)]);
    if (RadiancePeak(bounce.rgb) * bounce.w > limit) giReservoirs[tagAt] = 0u;
}

float GiGeometry(float3 n, float3 direction, float3 hitNormal, float d2)
{
    return saturate(dot(n,direction)) * saturate(dot(hitNormal,-direction)) / max(d2,0.01);
}

// Encode the next vertex with an 8-bit cosine direction index and
// an 8-bit distance. Use the same quantized normal for both traversals.
RayDesc GiTailRay(float3 position, float3 normal, uint tail)
{
    uint seed = tail & 255u;
    float2 uv = float2(frac(float(seed)*0.61803399), (float(seed)+0.5)/256.0);
    float2 oct = round(saturate(PackOctNormal(normal)*0.5+0.5)*1023.0);
    float3 axis = UnpackOctNormal(oct*(2.0/1023.0)-1.0);
    RayDesc ray;
    float bias = OriginBias(position,0.0);
    ray.Origin = position + bias*axis;
    ray.Direction = DiffuseDirection(axis,uv);
    ray.TMin = bias*0.5;
    ray.TMax = (tail >> 8u) ? float(tail >> 8u)/32.0 + 0.021 : 7.95;
    return ray;
}

uint GiStamp(GiPath path)
{
    uint key = ScreenSlot(path.position,0u);
    if (path.tail)
    {
        RayDesc ray = GiTailRay(path.position,path.normal,path.tail);
        key ^= Hash(ScreenSlot(ray.Origin + ray.Direction*(float(path.tail >> 8u)/32.0),0u));
    }
    return key;
}

void ExtendGi(inout GiPath path, HitInfo hit, uint seed)
{
    if (!hit.staticBuilding || hit.foliage || hit.t > 6.0 || hit.metallic > 0.1 ||
        hit.roughness < 0.45 || budgetPressure >= 0.75 || (seed & 7u)) return;
    uint index = (seed >> 3u) & 255u;
    RayDesc ray = GiTailRay(path.position,path.normal,index);
    CountEvent(57);
    float d;
    HitInfo terminal = (HitInfo)0;
    const bool useProbes = !(qualityFlags & (268435456u | 1u)) && probeHistory && budgetPressure < 0.5;
    if (useProbes)
    {
        if (!TraceMaterial(ray,RAY_FLAG_NONE,true,terminal) || !terminal.staticBuilding ||
            terminal.dynamic || terminal.foliage || terminal.metallic > 0.1) return;
        d = terminal.t;
    }
    else if (!TraceDistance(ray,d,true)) return;
    if (d < 0.12) return;
    float3 pos = ray.Origin + ray.Direction*d;
    float3 light;
    float confidence;
    bool seen = ScreenLightAt(pos,EyePosition(),0.05,false,false,light,confidence);
    if (!seen || confidence < 0.8)
    {
        if (!useProbes) return;
        // A hidden second wall can return light from the last completed
        // probe generation. Preserve its colour through both diffuse hits.
        float3 incident = CachedBounce(pos,terminal.worldNormal);
        if (RadiancePeak(incident) < 0.001) return;
        float3 reflected = incident * saturate(terminal.albedo) * (1.0-terminal.metallic);
        light = lerp(reflected,light,seen ? saturate(confidence) : 0.0);
    }
    // Add only local detail above the probe estimate. Clamp it before
    // adding it to the reservoir's proposal energy.
    float3 local = LimitRadiance(light,GiIncidentLimit)*saturate(hit.albedo);
    float3 estimate = CachedBounce(path.position,path.normal)*saturate(hit.albedo);
    float gain = 0.16 * GiBounceGain / ((1.0+0.08*hit.t*hit.t)*(1.0+0.1*d*d));
    float3 detail = max(0.0,local-estimate);
    if (RadiancePeak(detail)*gain < 0.0005) return;
    path.radiance = LimitRadiance(max(0.0,path.radiance + gain*detail),MaxGiBounce);
    path.tail = index | (uint(round(d*32.0)) << 8u);
}

float3 ResampleGi(uint2 cell, uint2 pixel, float3 relativePos, float3 origin, float3 n,
    RayDesc ray, HitInfo hit, float3 fresh, inout uint state, out float reuseFraction, out float4 connection)
{
    connection = 0.0;
    CountEvent(24);
    reuseFraction = 0.0;
    if (hit.dynamic || hit.t < 0.15 || hit.roughness < 0.24) return fresh;
#ifndef DXR_RASTER
    if (receiverReactive[pixel] > 0.2) return fresh;
#endif
    GiPath chosen;
    chosen.position = origin + ray.Direction * hit.t;
    chosen.normal = hit.worldNormal;
    chosen.radiance = fresh;
    chosen.geometry = GiGeometry(n, ray.Direction, chosen.normal, hit.t * hit.t);
    chosen.age = 0;
    if (chosen.geometry < 1e-5 || !all(isfinite(fresh))) return fresh;
#ifdef DXR_RASTER
    // The path integrator already owns the remaining bounces.
    const bool extended = false;
#else
    bool extended = !(qualityFlags & 4096u);
#endif
    chosen.tail = 0u;
    if (extended && RadiancePeak(fresh) > 0.001) ExtendGi(chosen,hit,Hash(state ^ 0x772ab931u));
    float sum = RadiancePeak(chosen.radiance);
    uint samples = 1;
    const float4 prev = mul(relativeWorldToPreviousClip, float4(relativePos,1.0));
#ifdef DXR_RASTER
    if ((giMode & RasterGiMask) == RasterGiReuse && prev.w > 0.01)
    {
        const float2 projected = (prev.xy/prev.w*float2(0.5,-0.5)+0.5)*float2(renderSize)+previousJitter;
#else
    if (giMode == RasterGiReuse && (flags & FlagHistoryValid) && prev.w > 0.01)
    {
        const float2 projected = PreviousReceiver(pixel, prev);
#endif
#ifdef DXR_RASTER
        const int2 center = PreviousRasterCell(projected);
#else
        const int2 center = PreviousCell(projected);
        const int2 side = (frame & 1u) ? int2(1,0) : int2(0,1);
        const int2 offset = (frame & 2u) ? side : -side;
#endif
#ifdef DXR_RASTER
        // Full spatio-temporal ReSTIR GI in Path Tracing: 1 temporal + 3 rotated-disk spatial neighbors (6..18 px).
        uint candidates = 4u;
        float spAngle = Random(state) * 6.2831853;
#else
        uint candidates = budgetPressure > 0.5 ? 1u : (extended && budgetPressure < 0.25 ? 3u : 2u);
        // Spend reconnection tests on noisy receivers. Uninitialised history,
        // disocclusions and large movements keep the pressure-based policy.
        if (!(qualityFlags & 2097152u) && passOptions.y && (flags & FlagAdaptive) &&
            all(center == int2(cell)) && length(projected - (float2(pixel)+0.5)) < 1.5)
        {
            uint originalCandidates = candidates;
            float4 moments = oldFastLighting[cell];
            float noise = 0.006 + 0.04 * RadiancePeak(abs(moments.rgb));
            if (moments.w >= 0.0 && moments.w < noise*noise && receiverReactive[pixel] < 0.02)
                candidates = 1u;
            else if (moments.w > 4.0*noise*noise && budgetPressure < 0.75)
                candidates = max(candidates, extended && budgetPressure < 0.5 ? 3u : 2u);
            if (candidates < originalCandidates) CountEvent(62);
            if (candidates > originalCandidates) CountEvent(63);
        }
#endif // DXR_RASTER
        [loop] for (uint j = 0; j < candidates; ++j)
        {
#ifdef DXR_RASTER
            int2 spOff = int2(0, 0);
            if (j > 0u)
            {
                float rad = j == 1u ? 2.5 : j == 2u ? 5.0 : 8.5;
                float a = spAngle + float(j - 1u) * 2.0943951;
                spOff = int2(round(float2(cos(a), sin(a)) * rad));
            }
            int2 tap = center + spOff;
#else
            int2 tap = center + (j == 0 ? int2(0,0) : j == 1 ? offset : int2(-offset.y,offset.x));
#endif
            if (any(tap < 0) || any(tap * 2 >= int2(renderSize))) continue;
            float4 guide = previousSurface[tap];
#ifdef DXR_RASTER
            float depthTol = j == 0u ? max(0.06, 0.012 * prev.w) : max(0.12, 0.025 * prev.w);
#else
            float depthTol = max(0.06, 0.012 * prev.w);
#endif
            if (guide.z <= 0.0 || abs(guide.z - prev.w) > depthTol ||
                dot(n,UnpackOctNormal(guide.xy)) < 0.95) continue;
            int2 a = tap * int2(4,2);
            uint tag = oldGiReservoirs[a + int2(3,0)];
            uint count = min(tag >> 24u, j == 0 ? 4u : 1u);
            uint age = (tag >> 20u) & 15u;
            if (!count || age >= 4u) continue;
            GiPath candidate = (GiPath)0;
            candidate.position = asfloat(uint3(oldGiReservoirs[a], oldGiReservoirs[a + int2(1,0)],
                oldGiReservoirs[a + int2(2,0)]));
            uint data = oldGiReservoirs[a + int2(2,1)];
            candidate.tail = extended ? data >> 16u : 0u;
            float3 d = candidate.position - origin;
            float d2 = dot(d,d);
            if (d2 < 0.0225 || d2 > 256.0) continue;
            candidate.normal = UnpackOctNormal(float2(tag & 1023u, (tag >> 10u) & 1023u) * (2.0/1023.0) - 1.0);
            candidate.geometry = GiGeometry(n, d * rsqrt(d2), candidate.normal, d2);
            if (GiStamp(candidate) != oldGiReservoirs[a + int2(3,1)]) continue;
            float oldGeometry = extended ? f16tof32(data & 65535u) : asfloat(data);
            float jacobian = candidate.geometry / max(oldGeometry, 1e-5);
            if (jacobian < 0.33 || jacobian > 3.0) continue;
            uint rg = oldGiReservoirs[a + int2(0,1)];
            uint bw = oldGiReservoirs[a + int2(1,1)];
            const float4 bounce = UnpackGiRadiance(rg, bw);
            candidate.radiance = bounce.rgb;
            candidate.age = age + 1u;
            float weight = RadiancePeak(candidate.radiance) * bounce.w * jacobian * count;
            if (!(weight > 0.0) || !isfinite(weight)) continue;
            CountEvent(25);
            samples += count;
            sum += weight;
            if (Random(state) * sum < weight) chosen = candidate;
        }
    }
    if (sum < 1e-5) return fresh;
    if (chosen.age)
    {
        // Verify both the connection and the continued presence of the endpoint.
        float3 delta = chosen.position - origin;
        float distanceToHit = length(delta);
        RayDesc testRay;
        testRay.Origin = origin;
        testRay.Direction = delta / distanceToHit;
        testRay.TMin = ray.TMin;
        float tolerance = max(0.001,2.0*OriginBias(chosen.position,distanceToHit));
        testRay.TMax = distanceToHit + tolerance;
        float t;
        if (!TraceDistance(testRay,t) || abs(t-distanceToHit) > tolerance) return fresh;
        if (chosen.tail)
        {
            RayDesc link = GiTailRay(chosen.position,chosen.normal,chosen.tail);
            float lengthNow;
            if (!TraceDistance(link,lengthNow,true) ||
                abs(lengthNow-float(chosen.tail >> 8u)/32.0) > 0.02) return fresh;
            CountEvent(58);
        }
        connection = float4(testRay.Direction,distanceToHit);
        CountEvent(26);
    }
    // Store the same energy that can reach the receiver. Otherwise a
    // large Jacobian survives the output clamp and biases the next draw.
    const float peak = max(1e-6, RadiancePeak(chosen.radiance));
    // Independent PT uses incident radiance before throughput. The legacy
    // bounce gain belongs to the screen estimator. TraceSegment limits the
    // actual PT contribution after attenuation and path weighting.
    float mean = sum / samples;
#ifdef DXR_RASTER
    bool pt = parity == 22u && (giMode & RasterIndependent);
    if (pt && samples == 1u) SamplingEvent(GiFresh);
    if (pt && mean > MaxGiBounce) SamplingEvent(GiAboveLegacy);
    if (!pt) mean = min(MaxGiBounce,mean);
#else
    mean = min(MaxGiBounce,mean);
#endif
    const float normalization = min(4.0, mean / peak);
    uint2 dest = cell * uint2(4,2);
    uint2 oct = uint2(round(saturate(PackOctNormal(chosen.normal)*0.5+0.5)*1023.0));
    uint3 rgb = f32tof16(clamp(chosen.radiance,0.0,65504.0));
    giReservoirs[dest] = asuint(chosen.position.x);
    giReservoirs[dest + uint2(1,0)] = asuint(chosen.position.y);
    giReservoirs[dest + uint2(2,0)] = asuint(chosen.position.z);
    giReservoirs[dest + uint2(3,0)] = oct.x | (oct.y << 10u) | (chosen.age << 20u) | (samples << 24u);
    giReservoirs[dest + uint2(0,1)] = rgb.x | (rgb.y << 16u);
    giReservoirs[dest + uint2(1,1)] = rgb.z | (f32tof16(normalization) << 16u);
    giReservoirs[dest + uint2(2,1)] = extended ?
        (f32tof16(chosen.geometry) | (chosen.tail << 16u)) : asuint(chosen.geometry);
    giReservoirs[dest + uint2(3,1)] = GiStamp(chosen);
    reuseFraction = 1.0 - 1.0 / samples;
    return chosen.radiance * normalization;
}

RayDesc DiffuseSegment(float3 origin, float3 direction)
{
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = 0.035;
    ray.TMax = (flags & (FlagDiffuseGI | FlagEmissive)) ? 16.0 : 1.8;
    return ray;
}

RayDesc DiffuseRay(uint2 cell, float3 origin, float3 n)
{
    uint key = cell.x + cell.y * ((renderSize.x + 1u) >> 1u);
    return DiffuseSegment(origin, DiffuseDirection(n, DiffuseSample(key)));
}

// A five-frame cycle visits all four receiver offsets. Nonadjacent
// phases force a fresh trace after every reused sample, even as pressure changes.
static const uint ReusedDiffuseTag = 1u << 17; // outside instance and face bits
bool CanReuseLighting(uint2 cell, uint2 pixel, float3 relative, float dist, float3 n)
{
    const uint required = FlagLightingHistory | FlagHistoryValid | FlagDiffuseGI | 0x80000000u;
    if ((flags & required) != required || !passOptions.y || (qualityFlags & 1048576u) ||
        debugView || areaCount || dist < 12.0 || dist > 35.0) return false;
    const uint phase = (frame + (cell.x >> 3u) + 2u * (cell.y >> 3u)) % 5u;
    const bool adaptive = !(qualityFlags & 2097152u) && (flags & FlagAdaptive);
    if (phase != 0u && !(phase == 2u && (adaptive || budgetPressure >= 0.5))) return false;
    int2 tile = int2(floor((EyePosition().xy + relative.xy - gridOrigin.xy) / 24.0));
    if (any(tile < 0) || any(tile >= 16)) return false;
    uint i = tile.y * 16 + tile.x;
    if (!(cellKeys[i >> 2u][i & 3u] & 0x80000000u) || receiverReactive[pixel] > 0.02 ||
        (uint(materialId[pixel] * 255.0 + 0.5) & 7u) == 2u) return false;
    float4 prev = mul(relativeWorldToPreviousClip, float4(relative, 1.0));
    if (prev.w <= 0.01) return false;
    float2 projected = PreviousReceiver(pixel, prev);
    if (!all(isfinite(projected)) || length(projected - (float2(pixel) + 0.5)) > 1.25) return false;
    if (any(PreviousCell(projected) != int2(cell))) return false;
    float4 guide = previousSurface[cell];
    float luma = dot(max(sceneColor[pixel].rgb, 0.0), float3(0.2126,0.7152,0.0722));
    if (abs(guide.z - prev.w) > prev.w * 0.002 || dot(UnpackOctNormal(guide.xy), n) < 0.99 ||
        abs(abs(guide.w) - luma) > 0.04 * max(luma, 0.1)) return false;
    float4 recent = oldFastLighting[cell], slow = previousLighting[cell];
    if (adaptive)
    {
        float noise = 0.006 + 0.04 * RadiancePeak(abs(recent.rgb));
        // Reserve the extra phase for converged patches away from penumbrae.
        if (phase == 2u && budgetPressure < 0.5 &&
            (recent.a > noise*noise || (slow.a > 0.05 && slow.a < 0.55))) return false;
        if (recent.a > 4.0*noise*noise) return false;
    }
    return all(isfinite(slow)) && recent.a >= 0.0 && recent.a < 0.0004 &&
        RadiancePeak(abs(recent.rgb - slow.rgb)) < 0.02;
}

// Full-precision camera-relative position and normal reproduce the
// same ray during shading, even at shallow incidence on close surfaces.
struct PreparedReceiver
{
    float3 relative;
    float3 normal;
};
RWStructuredBuffer<PreparedReceiver> preparedReceivers : register(u35);
static const uint InvalidDiffuseTag = 1u << 18;
uint ReceiverIndex(uint2 cell)
{
    return cell.x + cell.y * ((renderSize.x + 1u) >> 1u);
}

// The current GI reservoir doubles as an eight-word hit record before
// resampling. Invalid and recycled tags never refer to a real instance.
bool GatherDiffuseRay(uint2 cell, out RayDesc ray, out uint inactiveTag)
{
    inactiveTag = (qualityFlags & 33554432u) ? 0u : InvalidDiffuseTag;
    ray = (RayDesc)0;
    if (any(cell * 2u >= renderSize)) return false;
    uint2 pixel = LightingPixel(cell);
    if (waterFlags && waterGuide[pixel].z > 0.0) return false;
    bool valid;
    float3 relative = RelativeWorldAt(int2(pixel),valid);
    float dist = length(relative);
    if (!valid || dist >= 100.0 - 40.0 * budgetPressure) return false;
    float3 n = DecodeGBufferNormal(gbufferNormal[pixel]);
    if (dot(n,relative) > 0.0) n = -n;
    if (!(qualityFlags & 33554432u))
    {
        PreparedReceiver receiver;
        receiver.relative = relative;
        receiver.normal = n;
        preparedReceivers[ReceiverIndex(cell)] = receiver;
    }
    if (CanReuseLighting(cell, pixel, relative, dist, n))
    {
        inactiveTag = ReusedDiffuseTag;
        return false;
    }
    float3 origin = EyePosition() + (relative + n * max(0.035,dist*0.001));
    ray = DiffuseRay(cell,origin,n);
    return true;
}

// Pack live rays at the front of the tile in direction octants. Keep
// full precision and the original cell so ShadeDiffuseHit reconstructs
// exactly the same sample, including on partial tiles.
groupshared uint diffuseBins[4];
groupshared float3 diffuseOrigins[128];
groupshared float3 diffuseDirections[128];
groupshared uint diffuseOwners[128];

[numthreads(16, 8, 1)]
void TraceDiffuseHits(uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    // Consecutive sets of 64 lanes own neighbouring 8x8 tiles. A shared
    // octant queue packs their sparse rays into the same active waves.
    const uint2 first = group.xy * uint2(16,8);
    uint2 cell = first + uint2((lane & 7u) + ((lane >> 6u) * 8u), (lane >> 3u) & 7u);
    RayDesc ray;
    uint inactiveTag;
    bool live = GatherDiffuseRay(cell, ray, inactiveTag);
    // Each inactive receiver owns its empty tag. Active tags are written
    // only by the tracing lane, so redistribution needs no device barrier.
    if (!live && all(cell * 2u < renderSize))
        giReservoirs[cell * uint2(4,2) + uint2(3,0)] = inactiveTag;
    if (!(disabledOptimizations & 32u))
    {
        const uint partition = (qualityFlags & 8388608u) ? lane >> 6u : 0u;
        const uint baseBin = partition*2u;
        const uint firstLane = partition*64u;
        if (lane < 4u) diffuseBins[lane] = 0u;
        GroupMemoryBarrierWithGroupSync();
        uint bin = (ray.Direction.x < 0.0 ? 1u : 0u) | (ray.Direction.y < 0.0 ? 2u : 0u) |
            (ray.Direction.z < 0.0 ? 4u : 0u);
        uint shift = (bin & 3u)*8u;
        uint2 vote = live ? (bin < 4u ? uint2(1,0) : uint2(0,1)) << shift : uint2(0,0);
        uint before = 0u;
        if (WaveActiveAllEqual(baseBin))
        {
            uint2 votes = WaveActiveSum(vote);
            uint2 base = 0u;
            if (WaveIsFirstLane())
            {
                InterlockedAdd(diffuseBins[baseBin],votes.x,base.x);
                InterlockedAdd(diffuseBins[baseBin+1u],votes.y,base.y);
            }
            uint2 prefix = WaveReadLaneFirst(base) + WavePrefixSum(vote);
            before = prefix[bin >> 2u];
        }
        else if (live)
            InterlockedAdd(diffuseBins[baseBin + (bin >> 2u)],1u << shift,before);
        uint rank = firstLane + ((before >> shift) & 255u);
        GroupMemoryBarrierWithGroupSync();
        uint count = 0u;
        [unroll] for (uint i = 0u; i < 8u; ++i)
        {
            uint size = (diffuseBins[baseBin + (i >> 2u)] >> ((i & 3u)*8u)) & 255u;
            if (i < bin) rank += size;
            count += size;
        }
        if (live)
        {
            diffuseOrigins[rank] = ray.Origin;
            diffuseDirections[rank] = ray.Direction;
            diffuseOwners[rank] = lane;
        }
        GroupMemoryBarrierWithGroupSync();
        if (lane >= firstLane + count) return;
        uint owner = diffuseOwners[lane];
        cell = first + uint2((owner & 7u) + ((owner >> 6u) * 8u), (owner >> 3u) & 7u);
        ray = DiffuseSegment(diffuseOrigins[lane], diffuseDirections[lane]);
    }
    else if (!live) return;
    uint2 at = cell * uint2(4,2);
    RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    q.TraceRayInline(scene,RAY_FLAG_NONE,WorldMask,ray);
    while (q.Proceed())
        if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE &&
            AcceptCandidateAlpha(q.CandidateInstanceID(),q.CandidatePrimitiveIndex(),q.CandidateTriangleBarycentrics(),q.WorldRayDirection(),q.CandidateTriangleRayT()))
            q.CommitNonOpaqueTriangleHit();
    if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
    {
        giReservoirs[at+uint2(3,0)] = 0u;
        return;
    }
    float t = q.CommittedRayT();
    float2 bary = q.CommittedTriangleBarycentrics();
    float3 local = mul(q.CommittedWorldToObject3x4(),float4(ray.Origin+ray.Direction*t,1));
    giReservoirs[at] = asuint(t);
    giReservoirs[at+uint2(1,0)] = asuint(bary.x);
    giReservoirs[at+uint2(2,0)] = asuint(bary.y);
    giReservoirs[at+uint2(3,0)] = (q.CommittedInstanceID()+1u) | (q.CommittedTriangleFrontFace() ? 65536u : 0u);
    giReservoirs[at+uint2(0,1)] = q.CommittedPrimitiveIndex();
    giReservoirs[at+uint2(1,1)] = asuint(local.x);
    giReservoirs[at+uint2(2,1)] = asuint(local.y);
    giReservoirs[at+uint2(3,1)] = asuint(local.z);
}

bool ShadeDiffuseHit(uint2 cell, RayDesc ray, bool coarse, inout HitInfo hit)
{
    uint2 at = cell * uint2(4,2);
    uint tag = giReservoirs[at+uint2(3,0)];
    if (!tag) return false;
    uint instanceId = (tag & 65535u)-1u;
    hit.frontFace = (tag & 65536u) != 0u;
    hit.t = asfloat(giReservoirs[at]);
    float2 bary = asfloat(uint2(giReservoirs[at+uint2(1,0)],giReservoirs[at+uint2(2,0)]));
    uint primitiveId = giReservoirs[at+uint2(0,1)];
    float3 local = asfloat(uint3(giReservoirs[at+uint2(1,1)],giReservoirs[at+uint2(2,1)],giReservoirs[at+uint2(3,1)]));
    return ResolveMaterial(ray,coarse,hit,instanceId,primitiveId,bary,InstanceTransform(instanceId),local);
}

void ClearLightingSample(uint2 cell)
{
    lightingDelta[cell] = 0.0;
    if (passOptions.y) fastLighting[cell] = float4(0,0,0,-1);
    if (flags & FlagLightingHistory) lightingSurface[cell] = 0.0;
}

// Incoming radiance reflected by a nearby glossy surface onto the
// diffuse receiver. Keep this view-dependent term out of GI reservoirs.
float3 GlossyTransfer(HitInfo hit, float3 at, float3 incoming, float3 baseLight)
{
    if ((qualityFlags & 8192u) || hit.t > 5.0 || hit.roughness > 0.39 ||
        hit.foliage || hit.ticker || budgetPressure >= 0.6) return 0.0;
    float cosine = saturate(-dot(incoming,hit.worldNormal));
    float3 f0 = lerp(hit.specular.xxx,saturate(hit.albedo),hit.metallic);
    float3 response = f0 + (1.0-f0)*pow(1.0-cosine,5.0);
    if (RadiancePeak(response) < 0.055 || cosine < 0.04) return 0.0;
    RayDesc link;
    link.Origin = at + hit.worldNormal*0.035;
    link.Direction = reflect(incoming,hit.worldNormal);
    link.TMin = 0.035;
    link.TMax = min(maxRayDistance,24.0);
    CountEvent(59);
    float distanceHit;
    float3 source = 0.0;
    if (TraceDistance(link,distanceHit))
    {
        float confidence;
        if (!ScreenLightAt(link.Origin + link.Direction*distanceHit,EyePosition(),
                hit.roughness*hit.roughness*0.12,false,false,source,confidence)) return 0.0;
        source *= confidence;
        link.TMax = distanceHit;
    }
    else if (link.Direction.z > 0.15 && link.TMax >= 20.0)
        source = SkyRadiance(link.Direction)*smoothstep(0.15,0.65,link.Direction.z);
    else return 0.0;
    source *= PaneTransmission(link,link.TMax);
    float3 extra = max(0.0,source - max(baseLight,ambientColor*ambientScale));
    return LimitRadiance(extra*response,0.45) * (1.0-smoothstep(0.18,0.39,hit.roughness));
}

bool WriteLightingSample(uint3 id)
{
    if (blockerCount && !reuseBlockers)
    {
        shadowBlockers[uint2(id.x * 2u, id.y)] = 0u;
        shadowBlockers[uint2(id.x * 2u + 1u, id.y)] = 0u;
    }
#ifndef DEFERRED_DIFFUSE
    if (giMode) giReservoirs[id.xy * uint2(4,2) + uint2(3,0)] = 0u;
#endif
    if (flags & FlagReservoirs) reservoirs[uint2(id.x * 2u, id.y)] = 0u;
    const uint2 pixel = LightingPixel(id.xy);
    float3 relativePos, n;
#ifdef DEFERRED_DIFFUSE
    const uint2 hitTag = id.xy * uint2(4,2) + uint2(3,0);
    uint tag = giReservoirs[hitTag];
    if (tag == InvalidDiffuseTag)
    {
        giReservoirs[hitTag] = 0u;
        return false;
    }
    if (!(qualityFlags & 33554432u))
    {
        PreparedReceiver receiver = preparedReceivers[ReceiverIndex(id.xy)];
        relativePos = receiver.relative;
        n = receiver.normal;
    }
    else
#endif
    {
        if (waterFlags && waterGuide[pixel].z > 0.0) return false;
        bool valid;
        relativePos = RelativeWorldAt(int2(pixel), valid);
        if (!valid) return false;
        n = DecodeGBufferNormal(gbufferNormal[pixel]);
        if (dot(n, relativePos) > 0.0) n = -n;
    }
    const float3 eye = EyePosition();
    const float distanceToEye = length(relativePos);
    const float fade = 1.0 - smoothstep(65.0 - 30.0 * budgetPressure, 100.0 - 40.0 * budgetPressure, distanceToEye);
    if (fade <= 0.0) return false;
    const float3 origin = eye + (relativePos + n * max(0.035, distanceToEye * 0.001));
#ifdef DEFERRED_DIFFUSE
    const bool recycled = tag == ReusedDiffuseTag;
#else
    const bool recycled = CanReuseLighting(id.xy, pixel, relativePos, distanceToEye, n);
#endif
    if (recycled)
    {
#ifdef DEFERRED_DIFFUSE
        giReservoirs[hitTag] = 0u;
#endif
        lightingDelta[id.xy] = previousLighting[id.xy];
        fastLighting[id.xy] = oldFastLighting[id.xy];
        float luma = dot(max(sceneColor[pixel].rgb, 0.0), float3(0.2126,0.7152,0.0722));
        lightingSurface[id.xy] = float4(PackOctNormal(n), dot(worldToClip[3].xyz, relativePos), luma);
        CountEvent(60);
        return true;
    }
    float3 windowAbsorption = 0.0;
    float occlusion = 0.0;
    bool building = false;
    uint shadowState = Hash(pixel.x + pixel.y * renderSize.x + frame * 0x85ebca6bu + 1u);
    if ((flags & FlagSunShadows) && sunIntensity > 0.0 && dot(n, sunDirection) > 0.0)
    {
        const float direct = RadiancePeak(sunColor) * sunIntensity * saturate(dot(n, sunDirection));
        float3 direction = sunDirection;
        if (flags & FlagLightingHistory)
            direction = normalize(direction + LightDisk(direction, shadowState) * SunTangent());
        bool blocked = ReuseBuildingShadow(pixel, relativePos, n);
        if (!blocked && dot(n, direction) > 0.0)
            blocked = SunShadowSegment(id.xy, origin, direction, min(120.0, maxRayDistance), building);
        if (blocked)
            occlusion += 0.40 * direct / (direct + RadiancePeak(ambientColor) * ambientScale + 0.05);
        else if (budgetPressure < 0.75)
        {
            RayDesc paneRay;
            paneRay.Origin = origin;
            paneRay.Direction = direction;
            paneRay.TMin = 0.04;
            paneRay.TMax = min(maxRayDistance, 45.0);
            windowAbsorption = (1.0 - SunThroughGlass(paneRay)) * sunColor *
                (0.32 * sunIntensity * saturate(dot(n,direction)));
        }
    }
    StorefrontLighting shop = (StorefrontLighting)0;
    if (flags & (FlagLocalShadows | FlagReservoirs))
        occlusion += LocalOcclusion(id.xy, pixel, relativePos, n, origin, shadowState, shop);

    float3 indirect = 0.0;
    float giReuse = 0.0;
    float3 glossy = 0.0;
    if (flags & (FlagAmbientOcclusion | FlagDiffuseGI | FlagEmissive))
    {
        uint state = Hash(pixel.x + pixel.y * renderSize.x + frame * 0x9e3779b9u);
        RayDesc ray = DiffuseRay(id.xy,origin,n);
        CountEvent(4);
        HitInfo hit = (HitInfo)0;
        bool solid;
#ifdef DEFERRED_DIFFUSE
        solid = ShadeDiffuseHit(id.xy, ray, budgetPressure > 0.0 || (flags & FlagAdaptive), hit);
        giReservoirs[id.xy * uint2(4,2) + uint2(3,0)] = 0u;
#else
        if (flags & FlagDiffuseGI)
            solid = TraceMaterial(ray, RAY_FLAG_NONE, budgetPressure > 0.0 || (flags & FlagAdaptive), hit);
        else
            solid = TraceDistance(ray, hit.t);
#endif
        if (solid && (flags & FlagAmbientOcclusion))
        {
            // The blue G-buffer channel already includes material and screen-space visibility.
            const float visibility = (flags & FlagScreenAO) ? saturate(gbufferSpecular[pixel].b) : 1.0;
            float obscured = 0.35 * saturate(1.0 - hit.t / 1.8);
            if (!(qualityFlags & 268435456u) && hit.t < 0.45 && distanceToEye < 18.0)
            {
                // Short rays closing against the receiver have stronger
                // contact. Keep grazing rays and native AO from doubling it.
                float facing = (flags & FlagDiffuseGI) ? saturate(-dot(ray.Direction,hit.worldNormal)) : 1.0;
                float close = (1.0-smoothstep(0.06,0.45,hit.t)) * (1.0-smoothstep(12.0,18.0,distanceToEye));
                obscured += 0.14 * facing * close * saturate(dot(n,ray.Direction));
            }
            occlusion += max(0.0, obscured - (1.0 - visibility)) / max(visibility, 0.01);
        }
        if (solid && (flags & FlagDiffuseGI))
        {
            const float3 at = origin + ray.Direction * hit.t;
            float confidence;
            float3 bounce = ShadeHit(hit, at, eye, -ray.Direction, 0.08, false, confidence);
            // SSGI covers only visible, nearby hits. Keep the off-screen and longer paths.
            if (flags & FlagScreenGI)
            {
                const float range = saturate(hit.t / max(0.1, screenGIRayLength));
                const float coverage = 1.0 - smoothstep(0.75 * screenGIRange, screenGIRange, dot(worldToClip[3].xyz, relativePos));
                bounce *= 1.0 - coverage * saturate(gridOrigin.w) * confidence * (1.0 - range * range);
            }
            float attenuation = GiBounceGain / (1.0 + 0.08 * hit.t * hit.t);
            // Short diffuse connections preserve local colour at seams.
            if (!(qualityFlags & 8192u) && hit.t < 1.2 && !hit.foliage)
            {
                float contact = (1.0-smoothstep(0.12,1.2,hit.t))*saturate(-dot(hit.worldNormal,ray.Direction));
                attenuation *= 1.0 + 0.22*contact;
            }
            indirect = LimitRadiance(bounce, GiIncidentLimit) * attenuation;
            glossy = GlossyTransfer(hit,at,ray.Direction,bounce)*attenuation;

        }
        float3 directEmission = 0.0;
        if ((flags & FlagEmissive) && (flags & FlagHasEmissive))
        {
            float t, diffuseWeight;
            const float4 emission = TraceLightingEmission(ray,solid ? hit.t : ray.TMax,t,false);
            const bool needWeight = (disabledOptimizations & 33554432u) || t >= 0.0;
            float3 guided = SampleSign(origin, n, ray.Direction, state, diffuseWeight, needWeight);
            if (t >= 0.0)
            {
                indirect *= emission.a;
                glossy *= emission.a;
                guided += emission.rgb * diffuseWeight;
            }
            // The same pane may already have contributed through either ray.
            // Use the area estimate as a floor instead of summing it twice.
            const float3 direct = shop.area + WindowLight(origin, n, state, shop.covered);
            directEmission = max(guided, direct) - shop.nativeFill;
        }
        // Only the diffuse bounce participates. Emissive sampling and native
        // storefront corrections stay current even when the bounce is reused.
        if (giMode && solid)
        {
            float4 unusedConnection;
            indirect = ResampleGi(id.xy, pixel, relativePos, origin, n, ray, hit, indirect, state, giReuse, unusedConnection);
        }
        indirect += directEmission + glossy;
        if (areaCount && (flags & FlagEmissive))
            indirect += EditedLight(origin,n,state);
    }
    if (flags & FlagProbes)
    {
        const float3 probes = ProbeLight(eye + relativePos, n, false);
        // Keep short-range path detail when the per-pixel integrator is also enabled.
        const float screenWeight = (flags & FlagScreenGI) ? saturate(gridOrigin.w) : 0.0;
        const float gain = (flags & FlagDiffuseGI) ? 0.08 : lerp(0.24, 0.08, screenWeight);
        indirect += probes * gain * (1.0 - giReuse);
    }
    const float shadow = shop.shadow + (1.0 - shop.shadow) * min(occlusion, 0.65);
    const float4 result = float4(indirect - windowAbsorption - shop.absorption, shadow) * fade;
    if (!all(isfinite(result))) return false;
    float4 filtered = result;
    float4 fastSample = float4(0,0,0,-1);
    if (flags & FlagLightingHistory)
        filtered = AccumulateLighting(id.xy, pixel, relativePos, n, result, building, fastSample);
    if (passOptions.y) fastLighting[id.xy] = fastSample;
    lightingDelta[id.xy] = filtered;
    return true;
}

[numthreads(8, 8, 1)]
void TraceLighting(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy * 2u >= renderSize)) return;
    // Each thread owns one cell. Keep reservoir and blocker initialization
    // independent since their writes can be skipped even for valid samples.
    const bool eager = (disabledOptimizations & 67108864u) != 0u;
    if (eager) ClearLightingSample(id.xy);
    const bool written = WriteLightingSample(id);
    if (!written && !eager) ClearLightingSample(id.xy);
}

// The D3D9 water draw owns the visibility mask. Its depth is linear view Z,
// including for ocean pixels whose opaque depth is the sky.
RWTexture2D<float4> waterDelta : register(u20);
RWTexture2D<float4> previousWater : register(u21);
RWTexture2D<uint> waterNormals : register(u22);
RWTexture2D<uint> previousWaterNormals : register(u23);

static const uint WaterReflection = 1u, WaterShadow = 2u, WaterRefraction = 4u, WaterCaustics = 8u;

float2 WakeTap(uint2 p, bool broad)
{
    uint id = p.y*96u + p.x;
    uint4 words = broad ? swellSlopes[id>>3u] : wakeSlopes[id>>3u];
    uint bits = words[(id>>1u)&3u] >> ((id&1u)*16u);
    return (float2(bits&255u,(bits>>8u)&255u)-128.0)/975.0;
}

float2 WakeSlope(float3 pos, bool broad)
{
    float4 grid = broad ? swellGrid : wakeGrid;
    float2 p = (pos.xy - grid.xy)*grid.z;
    if (grid.w < 0.5 || any(p < 2.0) || any(p >= 93.0)) return 0.0;
    uint2 at = uint2(p);
    float2 f = frac(p);
    float2 slope = lerp(lerp(WakeTap(at,broad),WakeTap(at+uint2(1,0),broad),f.x),
        lerp(WakeTap(at+uint2(0,1),broad),WakeTap(at+1u,broad),f.x),f.y);
    float2 edge = min(p-2.0,93.0-p);
    return slope*saturate(min(edge.x,edge.y)*0.2);
}

float FoamTap(uint k)
{
    uint word = foamRows[k >> 5u][(k >> 3u) & 3u];
    return float((word >> ((k & 7u)*4u)) & 15u) / 15.0;
}

float WakeFoam(float2 pos)
{
    float2 p = ((pos-wakeGrid.xy)*wakeGrid.z-0.5)*0.5;
    if (wakeGrid.w < 0.5 || any(p < 0.0) || any(p >= 47.0)) return 0.0;
    uint k = uint(p.y)*48u + uint(p.x);
    float2 f = frac(p);
    return lerp(lerp(FoamTap(k),FoamTap(k+1u),f.x),
        lerp(FoamTap(k+48u),FoamTap(k+49u),f.x),f.y);
}

float2 RippleSlope(float3 pos)
{
    int2 cell = int2(floor((pos.xy - gridOrigin.xy - 64.0) / 8.0));
    if (!rippleCount || any(cell < 0) || any(cell >= 32)) return 0.0;
    uint address = cell.y * 32 + cell.x;
    uint mask = rippleCells[address >> 2u][address & 3u];
    float2 slope = 0.0;
    [loop] while (mask)
    {
        uint j = firstbitlow(mask);
        mask &= mask - 1u;
        float4 src = rippleSources[j];
        const float dz = src.z - pos.z;
        if (dz < -0.85 || dz > (src.w < 0.0 ? 1.05 : 0.85)) continue;
        const float age = abs(src.w);
        const float2 delta = pos.xy - src.xy;
        const float r = length(delta);
        const float phase = r - age * (src.w < 0.0 ? 1.7 : 3.2);
        if (abs(phase) >= 1.25) continue;
        const float envelope = (1.0 - smoothstep(0.0,1.25,abs(phase))) * saturate(1.0 - age / 1.4);
        slope += delta / max(0.1,r) * (sin(phase * 9.0) * envelope * ripplePower[j >> 2u][j & 3u]);
    }
    return clamp(slope, -0.12, 0.12);
}

float3 WaveNormal(float2 xy)
{
    return float3(xy, sqrt(saturate(1.0 - dot(xy,xy))));
}

float3 SurfaceWaveNormal(float2 xy, float3 pos, out float2 nearWake, out float2 ripple)
{
    nearWake = WakeSlope(pos,false);
    ripple = RippleSlope(pos) + nearWake + 0.42 * WakeSlope(pos,true);
    // Integer cycles per 1000 seconds keep phase continuous across the clock wrap.
    const float2 across = float2(-waterWind.y,waterWind.x);
    const float2 oblique = 0.8*waterWind.xy + 0.6*across;
    const float2 windSlope = waterWind.z * (
        0.008 * waterWind.xy * cos(dot(pos.xy,waterWind.xy)*1.12 - waterTime*(528.0*0.0062831853)) +
        0.005 * oblique * cos(dot(pos.xy,oblique)*2.65 - waterTime*(812.0*0.0062831853)));
    return normalize(WaveNormal(xy) + float3(ripple + windSlope,0.0));
}

static const float3 WaterExtinction = float3(0.55,0.26,0.18);

RayDesc WaterBedRay(float3 pos, float3 view, float3 n)
{
    RayDesc ray;
    ray.Origin = pos - float3(0,0,0.035);
    ray.Direction = refract(view,n,0.7502);
    ray.TMin = 0.03;
    ray.TMax = 24.0;
    return ray;
}

// Keep one material query and one lighting evaluation in the water path.
// The standalone transmission pass always selects the bed branch.
float3 WaterRayRadiance(RayDesc ray, float3 pos, float3 n, bool bedRay, out float travel, out uint owner)
{
    owner = 0u;
    travel = ray.TMax;
    float3 light = ambientColor * ambientScale;
    const float nl = saturate(dot(n,sunDirection));
    [branch] if (bedRay && sunIntensity > 0.0 && nl > 0.0 && sunDirection.z > 0.0)
    {
        if (!TraceShadowAny(pos + float3(0,0,0.045),sunDirection,min(maxRayDistance,120.0)))
            light += sunColor * sunIntensity * nl;
    }
    const float3 deep = light * float3(0.012,0.055,0.065);
    if (bedRay && ray.Direction.z >= -0.02) return deep;
    HitInfo hit;
    if (!TraceMaterial(ray,RAY_FLAG_NONE,false,hit))
    {
        if (bedRay) return deep;
        return SkyRadiance(ray.Direction);
    }
    travel = hit.t;
    owner = EmitterCoverOwner(hit);
    float3 hitPos = ray.Origin+ray.Direction*travel;
    float3 radiance = RebuiltLight(hit,hitPos,-ray.Direction,SurfaceLightOptions(!bedRay));
    if (!bedRay) return radiance;
#ifdef DXR_RASTER
    float2 uv = hitPos.xy*1.15+ray.Direction.xy*0.35;
    float a = sin(uv.x*2.1+waterTime)*cos(uv.y*2.3-waterTime*0.8);
    float b = sin(dot(uv,float2(2.38,-3.06))-waterTime*1.1)*cos(dot(uv,float2(2.85,1.95))+waterTime*0.6);
    float caustic = pow(saturate(0.5+0.25*(a+b)),4.0)*exp(-travel*0.22);
    radiance += hit.albedo*max(light-ambientColor*ambientScale,0.0)*caustic*saturate(hit.worldNormal.z);
#endif
    float depth = max(0.0,pos.z-hitPos.z);
    float sunPath = depth/max(0.2,sunDirection.z);
    // The bed receives attenuated sunlight before the return through water.
    float sunFraction = saturate(nl*sunIntensity/max(0.001,nl*sunIntensity+RadiancePeak(ambientColor)*ambientScale));
    radiance *= lerp(1.0,exp(-sunPath*WaterExtinction),sunFraction);
    return lerp(deep, radiance, exp(-travel * WaterExtinction));
}

float3 SceneWaterTransmission(float3 pos, float3 view, float3 n)
{
    float travel;
    uint owner;
    return WaterRayRadiance(WaterBedRay(pos,view,n),pos,n,true,travel,owner);
}

float3 WaterRelative(uint2 pixel, float depth)
{
    bool valid;
    const float3 v = UnprojectRelative(float2(pixel) + 0.5, 0.0, valid);
    return valid ? v * (depth / max(1e-6, dot(worldToClip[3].xyz, v))) : 0.0;
}

// Project a point on the same water plane into the full-resolution guide.
// Interpolate only valid water texels so a shoreline or a boat cannot bend the rays.
float3 WaterSunSlope(float3 relativePos)
{
    const float4 clip = mul(worldToClip, float4(relativePos, 0.0));
    if (clip.w <= 0.01) return 0.0;
    const float2 uv = clip.xy / clip.w * float2(0.5,-0.5) + 0.5;
    const float2 at = uv * float2(renderSize) + jitter - 0.5;
    const int2 cell = int2(floor(at));
    if (any(cell < 0) || any(cell + 1 >= int2(renderSize))) return 0.0;
    const float2 f = frac(at);
    float2 normalXY = 0.0;
    float weight = 0.0;
    [unroll]
    for (int k = 0; k < 4; ++k)
    {
        const int2 corner = int2(k & 1,k >> 1);
        const float4 g = waterGuide[cell + corner];
        if (g.z <= 0.0 || !all(isfinite(g)) || abs(g.z - clip.w) > max(0.08,0.02 * clip.w)) continue;
        const float2 w = lerp(1.0 - f,f,float2(corner));
        weight += w.x * w.y;
        normalXY += g.xy * (w.x * w.y);
    }
    if (weight < 0.5) return 0.0;
    const float3 ray = refract(-sunDirection,WaveNormal(normalXY / weight),0.7502);
    if (ray.z >= -0.05) return 0.0;
    return float3(ray.xy / -ray.z, smoothstep(0.5,1.0,weight));
}

// The derivative of the game's bilinear wave map jumps at texel boundaries.
// Estimate the Jacobian of the refracted footprint over a disk in metres.
// Opposite samples cancel uniform tilt. The six axes have sum(axis * axis^T) = 3 I.
float WaterFocus(float3 relativePos, float drop)
{
    if (drop < 0.06 || drop > 6.0) return 0.0;
    const float radius = 0.12 + 0.06 * saturate(drop * 0.5);
    float2 dx = 0.0, dy = 0.0;
    float support = 0.0;
    [loop]
    for (int i = 0; i < 6; ++i)
    {
        const float angle = (i + 0.5) * 0.523598776;
        const float2 axis = float2(cos(angle),sin(angle));
        const float3 offset = float3(axis * radius,0.0);
        const float3 plus = WaterSunSlope(relativePos + offset);
        const float3 minus = WaterSunSlope(relativePos - offset);
        const float w = min(plus.z,minus.z);
        const float2 change = (plus.xy - minus.xy) * w;
        dx += axis.x * change;
        dy += axis.y * change;
        support += w;
    }
    const float scale = drop / (6.0 * radius);
    const float2 a = float2(1,0) + dx * scale;
    const float2 b = float2(0,1) + dy * scale;
    const float projected = abs(a.x * b.y - a.y * b.x);
    // Compress the peak continuously near folds instead of clipping it to a flat patch.
    const float focus = saturate((1.0 - projected) / (1.0 + 0.6 * projected));
    return focus * smoothstep(2.0,5.5,support) * (1.0 - smoothstep(2.0,6.0,drop));
}

float FoamNoise(float2 p)
{
    const int2 cell = int2(floor(p));
    const float2 f = smoothstep(0.0,1.0,frac(p));
    float result = 0.0;
    [unroll]
    for (int i = 0; i < 4; ++i)
    {
        const int2 corner = int2(i & 1,i >> 1);
        const uint2 key = asuint(cell + corner);
        const float2 w = lerp(1.0 - f,f,float2(corner));
        result += w.x * w.y * float(Hash(key.x * 73856093u ^ key.y * 19349663u) >> 8) * (1.0 / 16777216.0);
    }
    return result;
}

// Look across the water plane in metres. Only accept a break in the mask
// with nearby solid geometry, so screen edges and distant silhouettes stay clear.
float WaterContact(float3 relativePos, float2 offset)
{
    const float4 clip = mul(worldToClip,float4(relativePos + float3(offset,0.0),0.0));
    if (clip.w <= 0.01) return 0.0;
    const float2 uv = clip.xy / clip.w * float2(0.5,-0.5) + 0.5;
    const int2 tap = int2(floor(uv * float2(renderSize) + jitter));
    if (any(tap < 0) || any(tap >= int2(renderSize))) return 0.0;
    if (waterGuide[tap].z > 0.0) return 0.0;
    bool valid;
    const float3 hit = RelativeWorldAt(tap,valid) - relativePos;
    if (!valid || hit.z < -0.06) return 0.0;
    return (1.0 - smoothstep(0.08,0.42,length(hit.xy))) * (1.0 - smoothstep(0.12,0.48,abs(hit.z)));
}

float ShoreFoam(float3 relativePos, float2 slope, float dist, out float2 breaker)
{
    breaker = 0.0;
    float2 shore = 0.0;
    if (dist > 42.0) return 0.0;
    float contact = 0.0;
    [unroll]
    for (int i = 0; i < 8; ++i)
    {
        const float angle = i * 0.785398163;
        const float2 axis = float2(cos(angle),sin(angle));
        float weight = WaterContact(relativePos,axis * ((i & 1) ? 0.32 : 0.16));
        shore += axis * weight;
        contact += weight;
    }
    if (contact <= 0.0) return 0.0;
    const float2 p = (EyePosition().xy + relativePos.xy) + slope * 0.12;
    // Periodic drift keeps the 1000-second clock wrap continuous.
    const float2 drift = float2(sin(waterTime * 1.25663706),cos(waterTime * 0.9424778));
    const float swell = FoamNoise(p * 2.7 + drift * 0.45);
    const float2 q = float2(p.x + p.y,p.y - p.x);
    const float bubbles = FoamNoise(q * 9.0 - drift + swell * 1.5);
    const float fade = 1.0 - smoothstep(22.0,42.0,dist);
    const float runup = saturate(contact*0.32);
    const float phase = waterTime*2.51327412 - runup*3.0 + swell;
    const float crest = smoothstep(-0.2,0.9,sin(phase));
    breaker = shore/max(1.0,length(shore)) * (cos(phase)*runup*fade*(0.035+0.055*saturate(waterWind.z)));
    const float band = saturate(runup*(0.65+0.7*crest) + (swell-0.5)*0.6);
    return 0.78 * band * smoothstep(0.16,0.72,bubbles + band * 0.24) * fade;
}

// Water tiles follow the two full-resolution reflection lists.
uint WaterTileBase()
{
    const uint2 grid = (renderSize + 7u) / 8u;
    return WORK_LIST_HEADER + 4u * grid.x * grid.y;
}

bool WaterSample(float4 g)
{
    const float reach = min(maxRayDistance, 160.0) * (1.0 - 0.45 * budgetPressure);
    return g.z > 0.0 && g.z < reach && all(isfinite(g));
}

[numthreads(8,8,1)]
void ClassifyWater(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    if (lane == 0u) occupied = 0u;
    GroupMemoryBarrierWithGroupSync();
    const bool inside = all(id.xy * 2u < renderSize);
    const bool wet = inside && WaterSample(waterGuide[LightingPixel(id.xy)]);
    if (WaveActiveAnyTrue(wet) && WaveIsFirstLane()) InterlockedOr(occupied, 1u);
    GroupMemoryBarrierWithGroupSync();
    if (occupied)
    {
        if (lane == 0u)
        {
            uint index;
            InterlockedAdd(workList[WATER_TILE_COUNT], 1u, index);
            workList[WaterTileBase() + index] = group.x | (group.y << 16);
        }
    }
    else if (inside && waterFlags)
    {
        // Resolve and the next history lookup both reject zero depth.
        waterDelta[id.xy] = 0.0;
    }
}

[numthreads(8,8,1)]
void TraceWater(uint3 id : SV_DispatchThreadID)
{
    if (waterHistory & 2u)
    {
        const uint index = (id.y >> 3) * 256u + (id.x >> 3);
        if (index >= workList[WATER_TILE_COUNT]) return;
        const uint tile = workList[WaterTileBase() + index];
        id.xy = uint2(tile & 65535u, tile >> 16) * 8u + (id.xy & 7u);
    }
    if (any(id.xy * 2u >= renderSize)) return;
    waterDelta[id.xy] = 0.0;
    waterNormals[id.xy] = 0u;
    const uint2 pixel = LightingPixel(id.xy);
    const float4 g = waterGuide[pixel];
    if (!WaterSample(g)) return;
    const float3 relativePos = WaterRelative(pixel,g.z);
    const float dist = length(relativePos);
    const float reach = min(maxRayDistance, 160.0) * (1.0 - 0.45 * budgetPressure);
    if (dist < 0.05 || dist >= reach) return;
    const float3 pos = EyePosition() + relativePos;
    const float3 view = relativePos / dist;
    float2 nearWake, ripple;
    float2 breaker;
    float surf = ShoreFoam(relativePos,g.xy,dist,breaker);
    const float3 n = normalize(SurfaceWaveNormal(g.xy,pos,nearWake,ripple)+float3(breaker,0.0));
    const float cosine = saturate(dot(-view,n));
    if (cosine <= 0.0) return;
    CountEvent(11);
    const float fresnel = 0.0204 + 0.9796 * pow(1.0 - cosine, 5.0);
    const float3 base = max(sceneColor[pixel].rgb,0.0);
    const float transmitted = (1.0 - fresnel) * (1.0 - g.w);
    float3 delta = 0.0;
    float3 virtualWaterHit = relativePos;
    bool moving = dot(ripple,ripple) > 0.000025;
    uint kind = 0u;
    uint state = Hash(pixel.x + pixel.y * renderSize.x + frame * 0x9e3779b9u + 1u);
    const float3 above = pos + float3(0,0,0.045);
    const float nl = saturate(dot(n,sunDirection));
    bool blocked = false;
    if ((waterFlags & (WaterShadow | WaterCaustics)) && sunIntensity > 0.0 && nl > 0.0 && sunDirection.z > 0.0)
    {
        const float3 dir = normalize(sunDirection + LightDisk(sunDirection,state) * SunTangent());
        CountEvent(13);
        blocked = TraceShadowAny(above,dir,min(maxRayDistance,120.0));
        if (blocked && (waterFlags & WaterShadow))
        {
            const float3 direct = max(0.0, sunColor * sunIntensity * nl);
            delta -= base * transmitted * 0.42 * direct / (direct + ambientColor * ambientScale + 0.05);
            kind |= 1u;
        }
    }

    if ((waterFlags & WaterReflection) && g.w < 0.85 && waterIntensity > 0.0)
    {
        RayDesc ray;
        ray.Origin = above;
        ray.Direction = reflect(view,n);
        ray.TMin = 0.05;
        ray.TMax = maxRayDistance * (1.0 - budgetPressure * 0.45);
        if (ray.Direction.z > 0.0)
        {
            const float rough = 0.015 + 0.09 * saturate(length(g.xy) + surfaceWetness.w * 0.35);
            if (flags & FlagRoughRays)
                ray.Direction = normalize(ray.Direction + LightDisk(ray.Direction,state) * min(rough,ray.Direction.z));
            HitInfo hit;
            CountEvent(12);
            const bool solid = TraceMaterial(ray,RAY_FLAG_NONE,budgetPressure > 0.5,hit,dist < 30.0);
            float3 radiance = 0.0;
            float confidence = 0.0;
            if (solid)
            {
                radiance = ShadeHit(hit,ray.Origin + hit.t * ray.Direction + hit.paneOffset,EyePosition(),-ray.Direction,rough,false,confidence,1.0,true);
                // Reflect the remote hit through the tangent plane. A moving
                // object can reuse the previous target only with known motion.
                virtualWaterHit += reflect(hit.t*ray.Direction + hit.paneOffset + hit.motion.xyz,n);
                moving = moving || (hit.dynamic && (hit.motion.w<=0.0 || fresnel<=0.45));
            }
            float t;
            uint dynamicEmission;
            const float4 emission = ReflectionEmission(ray,solid ? hit.t : ray.TMax,t, dynamicEmission, EmitterCoverOwner(hit),8u);
            moving = moving || dynamicEmission != 0u || (solid && (hit.ticker || hit.emissionChanged));
            // Preserve the game's sky, clouds and distant reflection layer on a miss.
            if (solid || t >= 0.0)
            {
                kind |= 2u;
                const float fill = (1.0 - g.w) * (1.0 - smoothstep(0.6,0.85,g.w));
                const float3 reflected = LimitRadiance(CompositeThroughPanes(ray,solid ? hit.t : ray.TMax,8u,
                    radiance,emission,t,dynamicEmission,confidence),6.0);
                float4 air = ReflectedAir(ray, t > 0.0 ? t : hit.t);
                delta += (reflected * air.a + air.rgb - base) * (fresnel * fill * waterIntensity);
            }
        }
    }

    const bool caustics = (waterFlags & WaterCaustics) && !blocked && sunIntensity > 0.0 && sunDirection.z > 0.0 && nl > 0.0;
    // SSR confidence controls the reflection fill, not the visibility of sunlight on the bed.
    const bool refracting = (waterFlags & WaterRefraction) && transmitted > 0.02;
    if ((refracting || (caustics && 1.0 - fresnel > 0.02)) && dist < 45.0)
    {
        RayDesc ray;
        ray.Origin = pos - float3(0,0,0.035);
        ray.Direction = refract(view,n,0.7502);
        ray.TMin = 0.03;
        ray.TMax = 12.0;
        HitInfo bottom;
        if (ray.Direction.z < -0.02) CountEvent(14);
        if (ray.Direction.z < -0.02 && TraceMaterial(ray,RAY_FLAG_NONE,false,bottom))
        {
            CountEvent(15);
            kind |= 4u;
            moving = moving || bottom.dynamic;
            // Reuse the refraction hit for shallow, gently sloping beaches.
            const float drop = -ray.Direction.z * bottom.t;
            if (drop < 1.2 && !bottom.dynamic)
            {
                const float grain = FoamNoise(pos.xy*3.4);
                const float front = sin(waterTime*2.51327412 + drop*6.0 + grain);
                surf = max(surf, smoothstep(0.55,0.98,front)*(1.0-smoothstep(0.2,1.2,drop)) *
                    (1.0-smoothstep(22.0,42.0,dist))*grain*0.68);
            }
            const float3 transmission = exp(-bottom.t * WaterExtinction) *
                ((1.0 - fresnel) * (1.0 - smoothstep(25.0,45.0,dist)));
            if (refracting)
            {
                const float3 floorLight = RebuiltLight(bottom,ray.Origin + bottom.t * ray.Direction,-ray.Direction,SurfaceLightOptions());
                delta += (LimitRadiance(floorLight,2.0) - base) * transmission * (0.6 * (1.0 - g.w));
            }
            if (caustics)
            {
                const float focus = WaterFocus(relativePos,-ray.Direction.z * bottom.t);
                delta += transmission * bottom.albedo * sunColor * sunIntensity * (0.55 * nl * focus);
            }
        }
    }
    const float wakeFoam = max(WakeFoam(pos.xy),smoothstep(0.038,0.105,length(nearWake))) *
        (0.25 + 0.5 * FoamNoise(pos.xy*1.6 - waterWind.xy*sin(waterTime*0.2513274))) *
        (1.0-smoothstep(16.0,36.0,dist));
    const float foam = max(surf,wakeFoam);
    moving = moving || foam > 0.01 || dot(breaker,breaker) > 0.000025;
    if (foam > 0.0)
    {
        const float3 direct = !blocked && sunDirection.z > 0.0 ? sunColor * sunIntensity * nl : 0.0;
        const float3 white = float3(0.77,0.84,0.85) * max(0.0,ambientColor * ambientScale + direct);
        delta = lerp(delta,white - base,foam);
    }
    delta *= 1.0 - smoothstep(0.7 * reach,reach,dist);
    if (!all(isfinite(delta))) return;
    const uint2 xy = uint2(round(saturate(n.xy * 0.5 + 0.5) * 1023.0));
    const uint stamp = xy.x | (xy.y << 10u) | (uint(round(saturate(g.w)*255.0)) << 20u) |
        (kind << 28u) | (moving ? 0x80000000u : 0u);
    waterNormals[id.xy] = stamp;
    if ((waterHistory & 1u) && (flags & FlagHistoryValid) && !moving)
    {
        // Project the virtual object for reflection-dominated pixels. Keep
        // receiver depth for validation, as the target stores water depth.
        const float4 receiverPrev = mul(relativeWorldToPreviousClip,float4(relativePos,1.0));
        const bool remote = kind==2u && fresnel>0.45 && foam<0.01;
        const float4 prev = remote ? mul(relativeWorldToPreviousClip,float4(virtualWaterHit,1.0)) : receiverPrev;
        if (prev.w > 0.01)
        {
            const float2 q = (prev.xy / prev.w * float2(0.5,-0.5) + 0.5) * float2(renderSize) + previousJitter;
            const int2 tap = PreviousCell(q);
            if (all(tap >= 0) && all(tap * 2 < int2(renderSize)))
            {
                const float4 old = previousWater[tap];
                const uint tag = previousWaterNormals[tap];
                if ((tag >> 28u) == kind && old.w > 0.0 && abs(old.w - receiverPrev.w) < max(0.08,0.025 * receiverPrev.w))
                {
                    const float2 oldXY = float2(tag & 1023u,(tag >> 10u) & 1023u) * (2.0 / 1023.0) - 1.0;
                    const float oldSSR = float((tag >> 20u) & 255u) / 255.0;
                    const float keep = (1.0 - smoothstep(0.005,0.08,length(oldXY-n.xy))) *
                        (1.0 - smoothstep(0.03,0.3,abs(oldSSR-g.w)));
                    const float3 limit = 0.035 + 0.45 * abs(delta);
                    delta = lerp(delta,clamp(old.rgb,delta-limit,delta+limit),0.7 * keep);
                }
            }
        }
    }
    waterDelta[id.xy] = float4(delta, g.z);
}

float3 ResolveWater(uint2 pixel, float4 guide)
{
    float3 sum = 0.0;
    float weights = 0.0;
    const int2 low = int2(floor((float2(pixel) - float2(frame & 1u,(frame >> 1u) & 1u)) * 0.5));
    [unroll]
    for (int k = 0; k < 4; ++k)
    {
        const int2 cell = low + int2(k & 1,k >> 1);
        if (any(cell < 0) || any(cell * 2 >= int2(renderSize))) continue;
        const float4 value = waterDelta[cell];
        if (value.w <= 0.0) continue;
        const uint2 tap = LightingPixel(uint2(cell));
        const float4 other = waterGuide[tap];
        const float2 offset = float2(tap) - float2(pixel);
        const float2 slope = other.xy - guide.xy;
        const float w = exp2(-dot(offset,offset) - 95.0 * dot(slope,slope)) *
            saturate(1.0 - abs(value.w-guide.z) / max(0.12,0.05 * guide.z)) *
            saturate(1.0 - abs(other.w-guide.w) * 3.0);
        sum += value.rgb * w;
        weights += w;
    }
    return sum / max(0.12,weights);
}

uint FlashWordMask(float3 relativePos)
{
    if (!flashWords || !(flags & FlagLocalShadows)) return 0u;
    const LightIterator grid = BeginLights(EyePosition() + relativePos);
    if (!grid.inGrid || (disabledOptimizations & 4096u)) return flashWords;
    // This byte is built alongside the exact light masks.
    uint cell = grid.cellBase >> 1u;
    return (windowMasks[cell >> 2u][cell & 3u] >> 16u) & 255u;
}

// The native HDR buffer already contains the flashes. Estimate their share per
// channel and remove only the blocked fraction, outside the temporal filter.
float3 FlashShadow(float3 relativePos, float3 n, float3 tint, float3 source, float3 headroom, uint words)
{
    const float3 position = EyePosition() + relativePos;
    const LightIterator grid = BeginLights(position);
    const float distanceToEye = length(relativePos);
    const float fade = 1.0 - smoothstep(65.0 - 30.0 * budgetPressure, 100.0 - 40.0 * budgetPressure, distanceToEye);
    if (fade <= 0.0) return 0.0;
    if (dot(n, relativePos) > 0.0) n = -n;
    const float3 origin = EyePosition() + (relativePos + n * max(0.035, distanceToEye * 0.001));
    float3 incident = 0.0, blocked = 0.0;
    [loop]
    while (words != 0u)
    {
        const uint word = firstbitlow(words);
        words &= words - 1u;
        uint mask = flashMasks[word >> 2][word & 3u];
        if (grid.inGrid) mask &= lightMasks[grid.cellBase + (word >> 2)][word & 3u];
        [loop]
        while (mask != 0u)
        {
            const LocalLight lamp = lights[word * 32u + firstbitlow(mask)];
            mask &= mask - 1u;
            const float power = LampPower(lamp, position, n);
            if (power < 0.002) continue;
            const float3 radiance = lamp.color * (power / RadiancePeak(lamp.color));
            incident += radiance;
            if (BlockedPower(origin, lamp.position, power) > 0.0) blocked += radiance;
        }
    }
    if (!any(blocked > 0.0)) return 0.0;

    // The native pass may already have shadowed the flash. Total direct light
    // alone lets a second subtraction turn grey pavement cyan or green.
    // Estimate background illumination from channels the flash barely affects.
    // The fallback tint comes from the lit frame itself and cannot undo albedo.
    const float3 albedo = (flags & FlagHasDiffuse) ? max(tint, 0.04) : float3(1.0, 1.0, 1.0);
    const float3 illumination = max(0.0, source) / albedo;
    const float white = min(incident.r, min(incident.g, incident.b));
    const float3 chroma = incident - white;
    const float3 relative = chroma / max(RadiancePeak(chroma), 1e-6);
    const float3 reference = 1.0 - smoothstep(0.10, 0.65, relative);
    const float background = RadiancePeak(illumination * reference);
    const float3 excess = max(0.0, illumination - background);

    // Keep the original bounds for neutral light. Cap the coloured part
    // before sharing it between visible and occluded flashes of each colour.
    const float3 available = min(tint * incident, tint * white + albedo * excess);
    return min(available, headroom) * (blocked / max(incident, 1e-6)) * fade;
}

// Evaluate small ballistic spray clusters only in tiles covered by live impacts.
// The same ray distance test clips drops against water, hulls and the shoreline.
float4 WaterSpray(uint2 pixel, float3 relative, bool valid)
{
    if (!(passOptions.w & 1u)) return 0.0;
    uint2 tile = pixel*16u/renderSize;
    uint mask = sprayTiles[tile.y*4u+(tile.x>>2u)][tile.x & 3u];
    if (!mask) return 0.0;
    bool ok;
    float3 ray = UnprojectRelative(float2(pixel)+0.5,0.0,ok);
    if (!ok || dot(ray,ray) < 1e-12) return 0.0;
    ray = normalize(ray);
    float limit = valid ? length(relative) : 50.0;
    float opacity = 0.0, nearest = limit;
    uint budget = 4u;
    [loop] while (mask && budget)
    {
        uint j = firstbitlow(mask);
        mask &= mask-1u;
        float4 src = rippleSources[j];
        float3 origin = src.xyz-EyePosition();
        float along = dot(origin,ray);
        float3 offset = origin-ray*along;
        if (along < -3.0 || along > limit+3.0 || dot(offset,offset) > 9.0) continue;
        --budget;
        uint packed = sprayMotion[j>>2u][j&3u];
        uint seed = Hash((packed>>16u) ^ asuint(src.x) ^ Hash(asuint(src.y)));
        float heading = float(packed & 32767u)/5215.0-3.141593;
        float power = saturate(ripplePower[j>>2u][j&3u]*10.0);
        float t = src.w;
        [unroll] for (uint k = 0; k < 6u; ++k)
        {
            float angle = Random(seed)*6.2831853;
            if (packed & 32768u) angle = heading + ((k&1u) ? 1.0 : -1.0)*(1.3+angle*0.18);
            float speed = 1.2+Random(seed)*1.8;
            float height = (2.1+Random(seed)*2.1)*t*power-4.905*t*t;
            if (height <= 0.0) continue;
            float2 lateral = float2(cos(angle),sin(angle))*speed + waterWind.xy*0.25*saturate(waterWind.z);
            float3 dropPos = origin+float3(lateral*t,height);
            float depth = dot(dropPos,ray);
            if (depth <= 0.1 || depth >= limit) continue;
            float radius = 0.026 + 0.075*t;
            float3 delta = dropPos-depth*ray;
            float r2 = dot(delta,delta)/(radius*radius);
            if (r2 >= 1.0) continue;
            nearest = min(nearest,depth);
            opacity += (1.0-r2)*power *
                smoothstep(0.0,0.12,height)*(1.0-smoothstep(0.45,0.8,t));
        }
    }
    float3 tint = max(0.0,ambientColor*ambientScale+sunColor*sunIntensity*saturate(sunDirection.z));
    tint *= float3(0.8,0.87,0.9);
    if (opacity > 0.0 && (flags & FlagFog))
    {
        float4 air = FogAt(pixel,nearest);
        tint = tint*air.a+air.rgb;
    }
    return float4(tint,0.64*saturate(opacity));
}

// An 8x8 output group covers 4x4 half-resolution cells plus a one-cell
// border. Keep full precision across lanes, including the history owner.
struct ResolveTap
{
    float3 relativePos;
    float3 normal;
    float4 delta;
    uint valid;
};

groupshared ResolveTap resolveTile[36];
groupshared uint resolveActivity;
static const uint ResolveNonzero = 1u;
static const uint ResolveBright = 2u;

ResolveTap LoadResolveTap(int2 cell)
{
    ResolveTap sampleData = (ResolveTap)0;
    if (any(cell < 0) || any(cell * 2 >= int2(renderSize))) return sampleData;
    int2 tap = int2(LightingPixel(uint2(cell)));
    if (waterFlags && waterGuide[tap].z > 0.0) return sampleData;
    bool ok;
    sampleData.relativePos = RelativeWorldAt(tap,ok);
    if (!ok) return sampleData;
    sampleData.delta = lightingDelta[cell];
    if (!all(isfinite(sampleData.delta))) return sampleData;
    sampleData.normal = DecodeGBufferNormal(gbufferNormal[tap]);
    sampleData.valid = 1u;
    return sampleData;
}

[numthreads(8, 8, 1)]
void ResolveLighting(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex)
{
    const bool surface = (flags & (FlagProbes | FlagSunShadows | FlagLocalShadows |
        FlagAmbientOcclusion | FlagDiffuseGI | FlagEmissive)) != 0u;
    const bool tiled = surface && !(disabledOptimizations & 65536u);
    // Only uniform constants control the barrier. Edge and water lanes
    // must finish their loads before taking any per-pixel exit.
    if (tiled)
    {
        if (lane == 0u) resolveActivity = 0u;
        uint activity = 0u;
        if (lane < 36u)
        {
            int2 origin = int2(id.xy >> 3u) * 4 - 1;
            ResolveTap tap = LoadResolveTap(origin + int2(lane % 6u,lane / 6u));
            resolveTile[lane] = tap;
            if (tap.valid && any(tap.delta != 0.0))
            {
                activity = ResolveNonzero;
                // The outlier limit below is at least 0.03. Include the
                // entire border and leave a margin for float rounding.
                if (RadiancePeak(tap.delta.rgb) >= 0.029) activity |= ResolveBright;
            }
        }
        uint combined = WaveActiveBitOr(activity);
        GroupMemoryBarrierWithGroupSync();
        if (WaveIsFirstLane() && combined) InterlockedOr(resolveActivity,combined);
        GroupMemoryBarrierWithGroupSync();
    }
    if (any(id.xy >= renderSize)) return;
    const int2 pixel = int2(id.xy);
    const float4 source = sceneColor[pixel];
    if (waterFlags)
    {
        const float4 guide = waterGuide[pixel];
        if (guide.z > 0.0 && all(isfinite(guide)))
        {
            const float3 litWater = max(0.0, source.rgb + ResolveWater(id.xy,guide));
            float4 air = float4(0,0,0,1);
            float3 waterPos = WaterRelative(id.xy,guide.z);
            if (flags & FlagFog) air = FogAt(id.xy,length(waterPos));
            float4 spray = WaterSpray(id.xy,waterPos,true);
            litComposite[id.xy] = float4(lerp(litWater * air.a + air.rgb,spray.rgb,spray.a), source.a);
            return;
        }
    }
    bool valid;
    const float3 relativePos = RelativeWorldAt(pixel, valid);
    float4 fog = float4(0,0,0,1);
    if (flags & FlagFog) fog = FogAt(id.xy, valid ? length(relativePos) : 96.0);
    float4 spray = WaterSpray(id.xy,relativePos,valid);
    const float depth = dot(worldToClip[3].xyz, relativePos);
    float3 mirrorLight;
    LayerGuide mirrorGuide;
    float opticalReach = valid ? length(relativePos) : farClip;
    float3 opticalDir = relativePos/max(0.01,opticalReach);
    bool opticalValid = valid && depth > 0.01;
    if (!valid && (passOptions.w & 4u))
    {
        float3 nearPoint = UnprojectRelative(float2(pixel)+0.5,0.0,opticalValid);
        opticalDir = normalize(nearPoint);
    }
    [branch] if (opticalValid)
    {
        if (OpticalPrimary(id.xy,opticalDir,opticalReach,mirrorLight,mirrorGuide))
        {
            RayDesc camera;
            camera.Origin = EyePosition();
            camera.Direction = opticalDir;
            camera.TMin = nearClip;
            camera.TMax = opticalReach;
            if (flags & FlagFog) fog = FogAt(id.xy,opticalReach);
            mirrorLight *= PaneTransmission(camera,camera.TMax,8u | StorefrontMask);
            litComposite[id.xy] = float4(lerp(mirrorLight*fog.a+fog.rgb,spray.rgb,spray.a),source.a);
            return;
        }
    }
    if (!valid || !surface || depth <= 0.01 || depth > 100.0)
    {
        litComposite[id.xy] = float4(lerp(source.rgb * fog.a + fog.rgb,spray.rgb,spray.a), source.a);
        return;
    }
    const bool gi = (flags & (FlagDiffuseGI | FlagEmissive)) != 0u;
    const uint2 home = id.xy / 2u;
    const bool historyOwner = gi && (flags & FlagLightingHistory) && all(id.xy == LightingPixel(home));
    const uint activity = tiled ? resolveActivity : (ResolveNonzero | ResolveBright);
    const uint flashes = FlashWordMask(relativePos);
    // Flashes use full-resolution receivers even on empty half-res tiles.
    if (!(activity & ResolveNonzero) && !flashes)
    {
        if (historyOwner) previousLighting[home] = 0.0;
        litComposite[id.xy] = float4(lerp(source.rgb * fog.a + fog.rgb,spray.rgb,spray.a), source.a);
        return;
    }
    const bool checkOutliers = gi && (activity & ResolveBright);
    const int2 localCell = int2((id.xy & 7u) >> 1u);
    const int firstTap = localCell.y * 6 + localCell.x;
    const float3 n = DecodeGBufferNormal(gbufferNormal[pixel]);
    float4 sum = 0.0;
    float total = 0.0;
    float3 brightest = 0.0, second = 0.0;
    float4 centre = 0.0;
    float secondWeight = 0.0;
    float brightWeight = 0.0, positiveWeight = 0.0, energy = 0.0, energy2 = 0.0;
    [unroll]
    for (int i = 0; i < 9; ++i)
    {
        const int2 cell = pixel / 2 + int2(i % 3 - 1, i / 3 - 1);
        ResolveTap sampleData;
        [branch]
        if (tiled) sampleData = resolveTile[firstTap + (i / 3) * 6 + i % 3];
        else sampleData = LoadResolveTap(cell);
        if (!sampleData.valid) continue;
        const int2 tap = int2(LightingPixel(uint2(cell)));
        const float planeError = abs(dot(sampleData.relativePos - relativePos, n)) / max(0.05, depth * 0.005);
        const float similarity = saturate(dot(n, sampleData.normal));
        const float2 offset = float2(tap - pixel);
        const float w = exp2(-0.2 * dot(offset, offset) - 2.0 * planeError) * pow(similarity, 16.0);
        const float4 sampleDelta = sampleData.delta;
        if (i == 4) centre = sampleDelta;
        sum += sampleDelta * w;
        total += w;
        if (checkOutliers && w > 0.01)
        {
            const float3 positive = max(sampleDelta.rgb, 0.0);
            const float peak = RadiancePeak(positive);
            energy += w * peak;
            energy2 += w * peak * peak;
            positiveWeight += w;
            if (peak > RadiancePeak(brightest))
            {
                second = brightest;
                secondWeight = brightWeight;
                brightest = positive;
                brightWeight = w;
            }
            else if (peak > RadiancePeak(second))
            {
                second = positive;
                secondWeight = w;
            }
        }
    }
    // At disocclusions there is no history. Two bright samples in the
    // same footprint can inflate each other's variance. Exclude both only
    // when the remaining taps still describe the receiving surface.
    float others = positiveWeight - brightWeight;
    if (checkOutliers && others > max(0.6, brightWeight))
    {
        const float peak = RadiancePeak(brightest);
        energy -= brightWeight * peak;
        energy2 -= brightWeight * peak * peak;
        const bool pair = secondWeight > 0.0 && others - secondWeight > max(1.0, brightWeight + secondWeight);
        if (pair)
        {
            const float nextPeak = RadiancePeak(second);
            others -= secondWeight;
            energy -= secondWeight * nextPeak;
            energy2 -= secondWeight * nextPeak * nextPeak;
        }
        const float mean = max(0.0, energy / others);
        const float sigma = sqrt(max(0.0, energy2 / others - mean * mean));
        // Dark, well-supported neighbourhoods need a lower noise floor
        // even on the first frame after a disocclusion. Keep the larger
        // allowance at silhouettes and on genuinely bright surfaces.
        const float support = smoothstep(0.6, 1.5, others);
        const float floorLight = lerp(0.12, 0.03, support * (1.0 - smoothstep(0.0, 0.12, mean)));
        const float limit = floorLight + 2.0 * mean + 3.0 * sigma;
        sum.rgb -= (brightest - LimitRadiance(brightest, limit)) * brightWeight;
        if (pair) sum.rgb -= (second - LimitRadiance(second, limit)) * secondWeight;
        // Keep the centre's own value, never the upsampled average. This
        // avoids feeding neighbours back into the next reprojection.
        const float centrePeak = RadiancePeak(centre.rgb);
        if (historyOwner && centrePeak > limit && centrePeak >= (pair ? RadiancePeak(second) : peak))
        {
            centre.rgb = min(centre.rgb, 0.0) + LimitRadiance(max(centre.rgb, 0.0), limit);
            RejectGiOutlier(home, limit);
        }
    }
    // TraceLighting has finished all reads of the old history. Exactly
    // one lane per cell writes here, including on odd-sized targets.
    // Early exits for missing receivers have an invalid lightingSurface.
    if (historyOwner) previousLighting[home] = centre;
    // A thin receiver can miss every half-resolution tap and still cast or receive a flash shadow.
    const float4 correction = total >= 0.05 ? sum / max(total, 0.05) : 0.0;
    // Fall back to the HDR chromaticity on builds without a compatible diffuse buffer.
    const float3 tint = (flags & FlagHasDiffuse) ? gbufferDiffuse[pixel].rgb :
        saturate((max(source.rgb, 0.0) + 0.04) / (max(RadiancePeak(source.rgb), 0.0) + 0.16));
    // Bound the shadow correction by the direct-light headroom above the ambient estimate.
    float3 shadowable = source.rgb;
    if ((flags & FlagHasDiffuse) && (flags & (FlagSunShadows | FlagLocalShadows)))
        shadowable = max(0.0, source.rgb - tint * ambientColor * ambientScale * 0.85);
    float3 flashShadow = 0.0;
    if (flashes)
        flashShadow = FlashShadow(relativePos, n, tint, source.rgb, max(0.0, shadowable), flashes);
    // Signed storefront corrections share the bilateral lighting resolve. Never
    // remove ambient light or energy already taken by flash and generic shadows.
    const float3 remaining = max(0.0, shadowable - flashShadow) * (1.0 - correction.w);
    const float3 adjustment = max(tint * correction.rgb, -0.9 * remaining);
    const float3 lit = source.rgb - flashShadow - (shadowable - flashShadow) * correction.w + adjustment;
    litComposite[id.xy] = float4(lerp(lit * fog.a + fog.rgb,spray.rgb,spray.a), source.a);
}

#ifdef DXR_RASTER
#include "dxrgbuffer.hlsli"
#endif
