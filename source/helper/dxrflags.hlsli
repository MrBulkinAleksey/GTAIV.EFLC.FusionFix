#ifndef DXR_SURFACE_FLAGS
#define DXR_SURFACE_FLAGS

#ifdef __cplusplus
#include <cmath>
namespace DxrReflections
{
#define DXR_UINT unsigned
#define DXR_RGB float // Test the component-wise equations one channel at a time.
#define DXR_SHARED inline constexpr
#else
#define DXR_UINT uint
#define DXR_RGB float3
#define DXR_SHARED
#endif

// Schlick reflectance of one air/glass interface and the sum of
// repeated internal reflections in a clear parallel-sided sheet.
DXR_SHARED float PaneFresnel(float cosine, float ior)
{
    if (ior == 1.0f) return 0.0f;
    float r = (ior - 1.0f) / (ior + 1.0f);
    float t = 1.0f - cosine;
    float t2 = t * t;
    return r * r + (1.0f - r * r) * (t2 * t2 * t);
}

DXR_SHARED float PaneSheetReflection(float fresnel)
{
    return 2.0f * fresnel / (1.0f + fresnel);
}

DXR_SHARED float FadeAtLimit(float value, float start, float limit)
{
    if (value <= start) return 1.0f;
    if (value >= limit) return 0.0f;
    float t = (value-start)/(limit-start);
    return 1.0f - t*t*(3.0f-2.0f*t);
}

// Fade in the first ring of distinct texels instead of switching on
// four full taps at once when a pane's projected blur reaches 0.75 px.
DXR_SHARED float PaneNeighbourWeight(float radius)
{
    return FadeAtLimit(-radius,-1.0f,-0.75f);
}

// Only fade the correction, preserving the underlying lighting. The
// same limits gate the extra queries before the falloff is evaluated.
static DXR_SHARED const float GlossyTransferLimit = 5.0f;
static DXR_SHARED const float LampTintLimit = 20.0f;
static DXR_SHARED const float InteriorSunTintLimit = 24.0f;

DXR_SHARED float LightingDetailWeight(float distanceHit, float limit)
{
    return FadeAtLimit(distanceHit,0.9f*limit,limit);
}

// A side sample must agree with the central sheet. Ease out near
// the existing limits to avoid a brightness step as the glass moves.
DXR_SHARED float GlassFocusRange(float distanceHit)
{
    return FadeAtLimit(distanceHit,2.5f,3.0f);
}

static DXR_SHARED const float GlassFocusTolerance = 0.12f;

DXR_SHARED float GlassFocusAgreement(float separation, float normalDot)
{
    return FadeAtLimit(separation,0.08f,GlassFocusTolerance) * FadeAtLimit(-normalDot,-0.95f,-0.85f);
}

// Keep procedural samples stable when an effect moves between CPU and GPU.
DXR_SHARED DXR_UINT Hash(DXR_UINT value)
{
    value ^= value >> 16;
    value *= 0x7feb352du;
    value ^= value >> 15;
    value *= 0x846ca68bu;
    value ^= value >> 16;
    return value;
}

DXR_SHARED float SprayDropRadius(float age)
{
    return 0.026f + 0.075f * age;
}

// Signed age selects the slower pedestrian wave on both sides of the upload.
static DXR_SHARED const float RippleHalfWidth = 1.25f;
static DXR_SHARED const float RippleCellSize = 8.0f;

DXR_SHARED float RippleTravel(float signedAge)
{
    return signedAge < 0.0f ? -signedAge * 1.7f : signedAge * 3.2f;
}

#ifdef __cplusplus
struct RippleSpan { int first, last; };

inline constexpr RippleSpan RippleCells(float center, float radius)
{
    // Keep an empty span for a wave wholly outside the mask.
    const float lo = (center - radius) / RippleCellSize;
    const float hi = (center + radius) / RippleCellSize;
    if (!(hi >= 0.f && lo < 32.f)) return {0,-1};
    return {lo > 0.f ? int(lo) : 0, hi < 32.f ? int(hi) : 31};
}
#endif

// Air to water, shared by the viewing ray and the bounced sunlight.
DXR_SHARED float WaterFresnel(float cosine)
{
    const float grazing = 1.0f - cosine;
    const float square = grazing * grazing;
    return 0.0204f + 0.9796f * square * square * grazing;
}

DXR_SHARED float WaterDepthBand(float depth)
{
    const float relative = 0.05f * depth;
    return relative > 0.12f ? relative : 0.12f;
}

// The guide and the stored correction use the same half-float depth.
// No traced neighbour can lie beyond reach. Retain the full filter
// overlap for pixels at the far boundary.
DXR_SHARED bool WaterResolvePossible(float depth, float reach)
{
    return depth <= reach + WaterDepthBand(depth);
}

// At most one unit of support remains per unvisited opposing pair.
// The six-axis caustic estimate is zero at or below two units.
DXR_SHARED bool WaterFocusPossible(float support, DXR_UINT remaining)
{
    return support + float(remaining) > 2.0f;
}

// Reflect the incoming sun ray in a horizontal water plane. The source
// moves towards the sun from the receiver by rise * sun.xy / sun.z.
DXR_SHARED bool WaterBounceRange(float eyeHeight, float sunZ, float intensity)
{
    return eyeHeight > 0.0f && eyeHeight < 27.0f && sunZ > 0.16f && sunZ <= 1.0f && intensity > 0.0f;
}

DXR_SHARED float WaterSourceOffset(float sunAxis, float sunZ)
{
    return sunAxis / sunZ;
}

// Compression of a projected patch. Uniform tilt preserves area. Folds
// approach a bounded peak and divergence contributes no extra light.
DXR_SHARED float WaterConcentration(float determinant)
{
    const float area = determinant < 0.0f ? -determinant : determinant;
    return area < 1.0f ? (1.0f - area) / (1.0f + 0.6f * area) : 0.0f;
}

// A mixed water correction also carries a shadow or a bottom hit.
// Moving reflected geometry can only follow its own virtual image.
DXR_SHARED bool WaterFollowsReflection(DXR_UINT kind, float fresnel, float foam)
{
    return kind == 2u && fresnel > 0.45f && foam < 0.01f;
}

// The upper nibble has four static path combinations (bits 29 and 30).
// Reserve bit 31 alone for unusable history, and bits 31 + 29 for a
// tracked moving reflection. Either way bit 28 still carries visibility.
DXR_SHARED DXR_UINT WaterHistoryFlags(DXR_UINT kind, bool rejectHistory, bool dynamicReflection)
{
    if (rejectHistory) return 0x80000000u | ((kind & 1u) << 28u);
    return (kind << 28u) | (dynamicReflection ? 0x80000000u : 0u);
}

// Bit 28 doubles as a sun visibility marker for reflected caustics.
// Only water shadowing needs this bit to invalidate its own history.
DXR_SHARED bool WaterHistoryMatches(DXR_UINT previous, DXR_UINT current, bool shadows)
{
    const DXR_UINT mask = shadows ? 15u : 14u;
    return (((previous ^ current) >> 28u) & mask) == 0u;
}

static DXR_SHARED const DXR_UINT FlagHasEmissive = 1u << 7;
static DXR_SHARED const DXR_UINT FlagAmbientOcclusion = 1u << 8;
static DXR_SHARED const DXR_UINT FlagSunShadows = 1u << 9;
static DXR_SHARED const DXR_UINT FlagLocalShadows = 1u << 10;

// Only these effects consume the second, short-term lighting history.
static DXR_SHARED const DXR_UINT FlagDiffuseGI = 1u << 11;
static DXR_SHARED const DXR_UINT FlagEmissive = 1u << 12;
static DXR_SHARED const DXR_UINT FlagProbes = 1u << 28;

// One wrapped 16 x 16 x 8 grid. Each cell stores a tag, six
// directional lobes and two texels of depth moments.
static DXR_SHARED const DXR_UINT ProbeAtlasWidth = 16u * 9u;
static DXR_SHARED const DXR_UINT ProbeAtlasHeight = 16u * 8u;
static DXR_SHARED const float ProbeSpacing = 4.0f;
static DXR_SHARED const float ProbeRayReach = ProbeSpacing * 8.0f;
// Group 2x2 probe columns per geometry key. Anchor the 16x16 table at
// the same centre as the lighting grid so a 24 m scroll moves whole tiles.
static DXR_SHARED const float ProbeGeometryStep = ProbeSpacing * 2.0f;
static DXR_SHARED const float ProbeGeometryInset = 8.0f * (24.0f - ProbeGeometryStep);

// For an eye in cell k, the 16 samples run from k-7 to k+8. The
// symmetric seven-cell interior always has both interpolation endpoints.
static DXR_SHARED const DXR_UINT ProbeRadiusXY = 7u;
static DXR_SHARED const DXR_UINT ProbeRadiusZ = 3u;

DXR_SHARED float ProbeAxisWeight(float coord, float eye, DXR_UINT radius)
{
    const float offset = coord - eye / ProbeSpacing;
    // Fade over the last half cell, following the continuous camera position.
    const float weight = 2.0f * (float(radius) - (offset < 0.f ? -offset : offset));
    return weight <= 0.f ? 0.f : (weight >= 1.f ? 1.f : weight);
}

// The reservoir normalizes only the traced bounce. Dividing the separate
// receiver probe by its sample count makes a static wall brighten whenever
// paths expire or fail reconnection. Keep the same gain as a fresh ray.
DXR_SHARED float ReceiverProbeGain(bool diffuse, float screenWeight)
{
    return diffuse ? 0.08f : 0.08f + 0.16f * (1.0f - screenWeight);
}

DXR_SHARED DXR_UINT ProbeColumn(DXR_UINT x) { return (x & 15u) * 9u; }
DXR_SHARED DXR_UINT ProbeRow(DXR_UINT y, DXR_UINT z) { return (y & 15u) + (z & 7u) * 16u; }

DXR_SHARED DXR_UINT ProbeTagX(DXR_UINT x) { return Hash(x); }
DXR_SHARED DXR_UINT ProbeTagY(DXR_UINT y) { return Hash(y * 31u); }
DXR_SHARED DXR_UINT ProbeTagKey(DXR_UINT salt, DXR_UINT columnKey, DXR_UINT z)
{
    return Hash(salt ^ columnKey ^ z) & 2047u;
}

// In front of the mean blocker distance the variance bound is one,
// independently of the second moment stored in a separate texel.
DXR_SHARED float ProbeDepthExcess(float distanceToProbe, float mean)
{
    const float margin = 0.12f * ProbeSpacing;
    return distanceToProbe - mean - (margin < 0.35f ? margin : 0.35f);
}

// Blend visibility estimates only within the dominant-face seam.
DXR_SHARED float ProbeFaceWeight(float axis, float major)
{
    const float t = (major-axis)*10.0f;
    return t >= 1.0f ? 0.0f : 1.0f - t*t*(3.0f - 2.0f*t);
}

// Keep the normal hemisphere. A low mean blocker distance decreases
// the directional weight, without darkening uniform incident light.
DXR_SHARED float ProbeOpenness(float mean)
{
    return 0.65f + 0.35f * (mean >= ProbeSpacing ? 1.f : mean / ProbeSpacing);
}

DXR_SHARED DXR_UINT ProbeSampleIndex(DXR_UINT column, DXR_UINT row)
{
    // Preserve the ray sequence from the former second atlas slice.
    return column + (row + 128u) * ProbeAtlasWidth;
}

// A peak-only clamp penalises saturated diffuse sources at the same
// luminance. Retain half the peak weight to bound even deep blue hits.
// Use the same scalar for RGB and for the stored reservoir gain.
static DXR_SHARED const float ScreenRadianceLimit = 8.0f;
static DXR_SHARED const float GiIncidentLimit = 1.5f;
static DXR_SHARED const float GiBounceGain = 0.32f;
static DXR_SHARED const float GiBounceLimit = GiIncidentLimit * GiBounceGain;
static DXR_SHARED const float GiPeakWeight = 0.5f;
static DXR_SHARED const float MaxGiBouncePeak = GiBounceLimit / GiPeakWeight;

static DXR_SHARED const float GiTailConfidence = 0.8f;

// Both projections use the unnormalised segment between stored endpoints.
// The two cosine denominators supply an extra squared distance. Reject
// backfaces separately so two negative projections cannot make a path.
DXR_SHARED float GiProjectedGeometry(float receiver, float emitter, float distanceSq)
{
    return receiver > 0.0f && emitter > 0.0f && distanceSq >= 0.0225f ?
        (receiver * emitter) / (distanceSq * distanceSq) : 0.0f;
}

// Subtracting a nonnegative probe estimate cannot raise the peak.
// Keep the exact threshold for both the upper bound and the final detail.
DXR_SHARED bool GiTailContributes(float peak, float gain)
{
    return peak * gain >= 0.0005f;
}

// Squared RGB cosine preserves exposure changes within one material.
// Near black the colour direction is unreliable. Blend back to depth-only
// filtering when either squared length falls below the noise floor.
DXR_SHARED float GiChromaWeight(float centreSq, float tapSq, float agreement)
{
    const float noiseSq = 0.01f * 0.01f;
    const float regularizer = noiseSq * (centreSq + tapSq + noiseSq);
    const float cosineSq = (agreement * agreement + regularizer) / (centreSq * tapSq + regularizer);
    return cosineSq < 1.0f ? cosineSq : 1.0f;
}

DXR_SHARED float GiLimitedGain(float peak, float luminance, float gain, float limit)
{
    float energy = GiPeakWeight * peak + (1.0f - GiPeakWeight) * (luminance > 0.0f ? luminance : 0.0f);
    return energy * gain > limit ? limit / energy : gain;
}

// A short connection can boost the gain above GiBounceGain. Bound that
// boost even for screen hits and dynamic surfaces that skip resampling.
// At longer distances preserve the attenuation of the incident limit.
DXR_SHARED float GiFreshLimit(float attenuation)
{
    const float limit = GiIncidentLimit * attenuation;
    return limit < GiBounceLimit ? limit : GiBounceLimit;
}

// Only the visible fraction of the finite screen-space ray is covered.
// All inputs are in [0,1], with relative distance measured along the ray.
DXR_SHARED float GiResidual(float relativeDistance, float coverage, float intensity, float confidence)
{
    return 1.0f - coverage * intensity * confidence * (1.0f - relativeDistance * relativeDistance);
}

// Lens tags fit exactly in half precision. Zero is static, one is ambiguous.
static DXR_SHARED const DXR_UINT FirstControlTag = 2u;
static DXR_SHARED const DXR_UINT SirenTag = 2047u; // never reuse a previous flash
static DXR_SHARED const DXR_UINT FirstBandTag = 1025u;
static DXR_SHARED const DXR_UINT FirstLampTag = FirstBandTag + 16u * 32u;

// A sprite with negligible coverage and negligible light must not turn
// a native sky miss into a finite, history-rejecting reflection hit.
DXR_SHARED bool InvisibleSkyLayer(float distanceHit, float transmission, float peak)
{
    return distanceHit < 0.f && transmission >= 1.f - 1.f / 255.f && peak < 1.f / 1024.f;
}

DXR_SHARED bool HasReflectionEndpoint(bool solid, float source, float transmission, float peak)
{
    return solid || (source >= 0.f && !InvisibleSkyLayer(-1.f,transmission,peak));
}

// The open sky already includes scattering along the view ray. Only
// the covered part of a sprite needs air up to its finite endpoint.
DXR_SHARED float SkyLayerScatter(float transmission, bool openSky)
{
    return openSky ? 1.f - transmission : 1.f;
}

// Both terms have already been weighted by layer coverage. Only the
// finite part travels through the local segment of air.
DXR_SHARED DXR_RGB ReflectionThroughAir(DXR_RGB background, DXR_RGB foreground, float airTransmission,
    DXR_RGB scatter, bool openSky)
{
    return background * (openSky ? 1.f : airTransmission) + foreground * airTransmission + scatter;
}

// Water adds a correction to an existing image. A sky miss keeps the
// uncovered fraction, including HDR clouds beyond the ray radiance cap.
DXR_SHARED DXR_RGB ReplacedWaterColor(DXR_RGB base, DXR_RGB backgroundTint, bool solid)
{
    return solid ? base : base * (1.f - backgroundTint);
}

// Polished receivers can resolve both sides of a shadow within a single
// irradiance cell. Fade out borrowed light nearby.
DXR_SHARED float NearWorldWeight(float travel)
{
    return FadeAtLimit(travel,4.f,8.f);
}

DXR_SHARED float ReflectedWorldCacheWeight(float travel, float facing, bool world = true)
{
    if (!(facing > 0.f)) return 0.f;
    return world ? 1.f - NearWorldWeight(travel) : 1.f;
}

// An untagged static wall can still hide the opposite face from the
// camera. Its lighting model stays independent of the world HDR clamp.
DXR_SHARED bool ReflectedBuilding(bool world, bool building, bool moving, bool foliage, bool customPbr)
{
    return (world || building) && !moving && !foliage && !customPbr;
}

// Only the reflecting pane needs to be vertical. The reflected surface
// can turn from floor to wall to ceiling behind a single camera occluder.
static DXR_SHARED const float FacadeTiltLimit = 0.25f;
static DXR_SHARED const float FacadeRoughnessLimit = 0.22f;

DXR_SHARED bool MayNeedFacadeLighting(float receiverZ, float roughness)
{
    return receiverZ > -FacadeTiltLimit && receiverZ < FacadeTiltLimit && roughness < FacadeRoughnessLimit;
}

DXR_SHARED float FacadeLightingStrength(float receiverZ, float roughness)
{
    const float vertical = FadeAtLimit(receiverZ < 0.f ? -receiverZ : receiverZ,0.15f,FacadeTiltLimit);
    return vertical * FadeAtLimit(roughness,0.15f,FacadeRoughnessLimit);
}

DXR_SHARED float FacadeScreenWeight(float strength, float travel)
{
    return 1.f - strength * NearWorldWeight(travel);
}

// Each half-word holds a one-based current index. Zero expires the slot.
DXR_SHARED DXR_UINT RemappedLightIndex(DXR_UINT pair, DXR_UINT oldIndex)
{
    return ((pair >> ((oldIndex & 1u) * 16u)) & 0xffffu) - 1u;
}

static DXR_SHARED const DXR_UINT FogFlashBit = 0x8000u;

DXR_SHARED DXR_UINT FogSampleCount(DXR_UINT metadata)
{
    return (metadata >> 8u) & 127u;
}

// Sign and probe lighting can exist without a reservoir. A flash can
// coexist with a regular lamp and expires the combined RGB for one frame.
DXR_SHARED bool CanReuseFogIncident(DXR_UINT metadata, DXR_UINT mappedIndex, DXR_UINT currentCount)
{
    return !(metadata & FogFlashBit) && (!FogSampleCount(metadata) || mappedIndex < currentCount);
}

// Apply the same cutoff before drawing a lamp from the remaining ranks.
// A sample we would discard must not inflate the weight of the others.
DXR_SHARED bool RankedLampVisible(float score)
{
    return score > 0.002f;
}

// One full contribution or two half contributions. Keep these independent
// of the reservoir weight so visibility can mask each aperture separately.
struct FogApertureWeights
{
    float first, second;
};

DXR_SHARED FogApertureWeights FogWeights(float first, float second, bool split)
{
    FogApertureWeights weights;
    weights.first = split ? 0.5f * first : first;
    weights.second = split ? 0.5f * second : 0.f;
    return weights;
}

struct FogReservoir
{
    DXR_UINT id;
    FogApertureWeights apertures;
    float sum;
    DXR_UINT samples;
};

DXR_SHARED FogReservoir OfferFogLight(FogReservoir r, DXR_UINT candidate, FogApertureWeights apertures,
    float weight, float draw)
{
    r.sum += weight;
    if (draw * r.sum < weight)
    {
        r.id = candidate;
        r.apertures = apertures;
    }
    return r;
}

// Selection probability is peak * attenuation / total. The attenuation
// cancels, leaving the selected colour scaled to the eligible total.
DXR_SHARED float SampledLampScale(float total, float peak)
{
    return total / peak;
}

// When a nearby surface loses its screen lighting, two overlapping lamps
// can exchange first place. Shadow both across that boundary. Fade out
// the second test before another light can displace it at the next rank.
DXR_SHARED float SecondFacadeShadow(float localWeight, float second, float third, float pressure)
{
    if (localWeight <= 0.f || !RankedLampVisible(second) || third >= second) return 0.f;
    return localWeight * FadeAtLimit(third,0.8f * second,second) * FadeAtLimit(pressure,0.25f,0.5f);
}

// A zeroed frame has no vertex visibility adjustment, including when
// replaying older captures. The two channels share a per-frame bias.
DXR_SHARED float MaterialAmbientLoss(float r, float g, float weightR, float weightG, float bias)
{
    const float loss = bias - (r*weightR + g*weightG);
    return loss > 0.f ? (loss < 1.f ? loss : 1.f) : 0.f;
}

DXR_SHARED float DirectVisibilityWeight(float control, float ambientLoss)
{
    const float visibility = 1.f - ambientLoss;
    const float weight = visibility * visibility - control;
    return control < 0.f && weight < 1.f ? weight : 1.f;
}

// Vertex alpha encodes one of 15 controls. A mixed or invalid
// triangle needs per-vertex gains and cannot share a history tag.
DXR_SHARED DXR_UINT EmitterChannel(DXR_UINT a, DXR_UINT b, DXR_UINT c)
{
    const DXR_UINT channel = a >> 24u;
    return channel < 15u && (b >> 24u) == channel && (c >> 24u) == channel ? channel : 15u;
}

// Only a fully opaque source in front replaces the surface motion.
// A controlled emitter may also sit behind its own moving housing.
DXR_SHARED bool EmissionHidesSurface(float source, float distanceHit, float transmission)
{
    return source > 0.0f && source < distanceHit && transmission == 0.0f;
}

DXR_SHARED float EmissionReplayWeight(DXR_UINT tag, DXR_UINT replayMask, bool preFog, float screenWeight)
{
    const DXR_UINT replay = tag == SirenTag ? 4u : tag >= FirstBandTag && tag < FirstLampTag ? 2u :
                            tag >= FirstControlTag && tag < FirstBandTag ? 1u : 0u;
    return preFog && (replayMask & replay) != 0u ? screenWeight : 0.0f;
}

static DXR_SHARED const DXR_UINT RasterGiSeed = 1u;
static DXR_SHARED const DXR_UINT RasterGiReuse = 2u;
static DXR_SHARED const DXR_UINT RasterGiHitsOnly = 3u;

DXR_SHARED bool StoresGiReservoirs(DXR_UINT mode)
{
    return mode == RasterGiSeed || mode == RasterGiReuse;
}

// Each queue holds at most 128 rays, so no sum can carry into the
// next byte. Multiplication gives four inclusive prefix sums per word.
struct DiffuseQueueRange
{
    DXR_UINT offset;
    DXR_UINT count;
};

DXR_SHARED DiffuseQueueRange DiffuseOctantRange(DXR_UINT low, DXR_UINT high, DXR_UINT bin)
{
    const DXR_UINT first = low * 0x01010101u;
    const DXR_UINT second = high * 0x01010101u;
    const DXR_UINT exclusive = (bin < 4u ? first : second) << 8u;
    DiffuseQueueRange result;
    result.offset = ((exclusive >> ((bin & 3u) * 8u)) & 255u) + (bin < 4u ? 0u : first >> 24u);
    result.count = (first >> 24u) + (second >> 24u);
    return result;
}

DXR_SHARED DXR_UINT GlossyGiRow(DXR_UINT height, DXR_UINT cellY)
{
    return ((height + 1u) & ~1u) + (cellY >> 2u);
}

// A hit and a reservoir share a slot. Only a completed reservoir sets
// the high byte, so a temporary hit is already empty for both readers.
static DXR_SHARED const DXR_UINT ReusedDiffuseTag = 1u << 17;
static DXR_SHARED const DXR_UINT InvalidDiffuseTag = 1u << 18;
static DXR_SHARED const DXR_UINT ScreenDiffuseTag = 1u << 19;
static DXR_SHARED const DXR_UINT DiffuseLocalPosition = 1u << 20;
// No LightSurface bit in rasterSurfaces. Unlike a failed reconstruction,
// this cell cannot be sampled by the current spatial resolve.
static DXR_SHARED const DXR_UINT NoLightingReceiverTag = 1u << 21;
// Active receiver whose diffuse bounce is reconstructed by NRD checkerboard.
// Direct shadows, guides and screen-space contact AO still run on this cell.
static DXR_SHARED const DXR_UINT CheckerboardDiffuseTag = 1u << 22;
static DXR_SHARED const DXR_UINT GiNormalMask = (1u << 20u) - 1u;
static DXR_SHARED const DXR_UINT GiCountShift = 24u;

DXR_SHARED bool InactiveDiffuseHit(DXR_UINT tag)
{
    return (tag & (ReusedDiffuseTag | InvalidDiffuseTag | NoLightingReceiverTag)) != 0u;
}

// The local-position bit covers posed and rigid movers plus static
// materials needing object coordinates. It costs no extra metadata load.
DXR_SHARED DXR_UINT DiffuseShadeBin(DXR_UINT tag)
{
    if (!tag || tag == CheckerboardDiffuseTag || InactiveDiffuseHit(tag)) return 0u;
    if (tag == ScreenDiffuseTag) return 1u;
    return (tag & DiffuseLocalPosition) ? 3u : 2u;
}

DXR_SHARED DXR_UINT GiReservoirTag(DXR_UINT normalOct, DXR_UINT age, DXR_UINT samples)
{
    return (normalOct & GiNormalMask) | ((age & 15u) << 20u) | (samples << GiCountShift);
}

DXR_SHARED DXR_UINT GiReservoirAge(DXR_UINT tag)
{
    return (tag >> 20u) & 15u;
}

DXR_SHARED DXR_UINT DiffuseHitTag(DXR_UINT instanceId, bool frontFace, bool localPosition)
{
    return (instanceId + 1u) | (frontFace ? 65536u : 0u) | (localPosition ? DiffuseLocalPosition : 0u);
}

DXR_SHARED DXR_UINT GiReservoirCount(DXR_UINT tag)
{
    return tag >> GiCountShift;
}

// MatchLightingSurface returns a negative agreement for invalid depth.
// The variance estimate must belong to a usable reservoir receiver.
DXR_SHARED bool CompatibleGiSurface(float agreement)
{
    return agreement >= 0.95f;
}

// A noisy patch can keep a second or third connection for longer.
// Skip its moments fetch when neither variance extreme changes the count.
DXR_SHARED DXR_UINT GiCandidateCount(float pressure, bool extended, bool noisy)
{
    if (noisy ? pressure >= 0.75f : pressure > 0.5f) return 1u;
    return extended && pressure < (noisy ? 0.5f : 0.25f) ? 3u : 2u;
}

DXR_SHARED bool UseGiVariance(bool sameCell, float speed, float agreement)
{
    return sameCell && speed < 1.5f && CompatibleGiSurface(agreement);
}

static DXR_SHARED const DXR_UINT ReflectSurface = 1u << 30;
static DXR_SHARED const DXR_UINT LightSurface = 1u << 31;
static DXR_SHARED const DXR_UINT MirrorSlots = 262144u;
static DXR_SHARED const DXR_UINT WaterTileCountIndex = 52u;
static DXR_SHARED const DXR_UINT ReuseWaterHistory = 1u;
static DXR_SHARED const DXR_UINT WaterTileDispatch = 2u;
// Actual shader wave widths, ORed across a profile window. A pass that
// did not dispatch contributes zero. Widths are powers of two.
static DXR_SHARED const DXR_UINT ReflectionWave = 96u;
static DXR_SHARED const DXR_UINT DiffuseWave = 97u;
static DXR_SHARED const DXR_UINT LightingWave = 98u;
static DXR_SHARED const DXR_UINT ProbeWave = 99u;
static DXR_SHARED const DXR_UINT EventCount = ProbeWave + 1u;
static DXR_SHARED const DXR_UINT LensWords = 19u;
static DXR_SHARED const DXR_UINT HeaderWords = EventCount + 64u * LensWords;
static DXR_SHARED const DXR_UINT GuideTiles = 256u;

// For an in-bounds pixel, floor(pixel * tiles / extent) is unchanged
// by adding half a unit to the integer numerator. Both boundaries are
// then at least 0.5 / 16384 away, safely above FP32 error for <= 64
// tiles. Use a uniform reciprocal instead of a per-pixel integer divide.
DXR_SHARED DXR_UINT ScreenTileAxis(DXR_UINT pixel, DXR_UINT tiles, DXR_UINT extent)
{
    const float scaled = float(pixel) * float(tiles) + 0.5f;
    return DXR_UINT(scaled * (1.0f / float(extent)));
}

#ifndef __cplusplus
uint2 ScreenTile(uint2 pixel, uint2 tiles, uint2 size)
{
    return uint2(ScreenTileAxis(pixel.x,tiles.x,size.x), ScreenTileAxis(pixel.y,tiles.y,size.y));
}
#endif

// Each grid has a compact dispatch list and an equally sized bank of
// per-tile state. The shader uses the active grid, the host its capacity.
static DXR_SHARED const DXR_UINT ReflectionTileBase = HeaderWords + 2u * GuideTiles;

DXR_SHARED DXR_UINT WaterTileBase(DXR_UINT width, DXR_UINT height)
{
    return ReflectionTileBase + 2u * ((width + 7u) / 8u) * ((height + 7u) / 8u);
}

DXR_SHARED DXR_UINT WaterTileCapacity(DXR_UINT width, DXR_UINT height)
{
    return ((width + 15u) / 16u) * ((height + 15u) / 16u);
}

DXR_SHARED DXR_UINT WaterTileStateBase(DXR_UINT width, DXR_UINT height)
{
    return WaterTileBase(width,height) + WaterTileCapacity(width,height);
}

DXR_SHARED DXR_UINT WorkListWords(DXR_UINT width, DXR_UINT height)
{
    return WaterTileStateBase(width,height) + WaterTileCapacity(width,height);
}

static DXR_SHARED const float SpatialRoughness = 0.25f;
static DXR_SHARED const float SpatialRoughnessTolerance = 0.12f;

// Only static hits can contribute to the spatial kernel. A smoother
// neighbour can still supply its normal to a rougher centre.
DXR_SHARED bool SpatialNormalNeeded(float signedRoughness)
{
    return signedRoughness >= SpatialRoughness - SpatialRoughnessTolerance;
}

// Only roughness bytes below 51 (0.2) can carry a separate sharp layer.
// Test halfway between codes so the signed FP16 guide, including its
// emission tag, always agrees with the original receiver byte.
DXR_SHARED bool SupportsSharpLayer(float roughness)
{
    return roughness < 50.5f / 255.0f;
}

// History W stores distance, -1 for sky, -2 for untagged emission
// or -(tag+1). Both kinds of emission require a fresh ray. Only a
// matched source tag can additionally authorize temporal blending.
static DXR_SHARED const float TransientEmission = -2.0f;

DXR_SHARED bool EmissionHistory(float historyW)
{
    return historyW <= TransientEmission;
}

// Both history and the upscaler follow this virtual point. An emission
// tag carries source information in place of a rigid displacement.
DXR_SHARED bool ProjectsMirrorImage(float travel, float roughness, bool emission)
{
    return !emission && travel > 0.0f && SupportsSharpLayer(roughness);
}

// Average reciprocal virtual depth along the centre view ray. Relative
// weights keep the mean in travel units without subtracting two large ranges.
// Reject misses and fade neighbours out at reflected depth discontinuities.
DXR_SHARED float VirtualTravelWeight(float eyeRange, float travel, float other)
{
    if (!(eyeRange > 0.f && travel > 0.f && other > 0.f)) return 0.f;
    const float limit = 0.1f + 0.08f * travel;
    const float delta = other - travel;
    if (!(delta > -limit && delta < limit)) return 0.f;
    const float fraction = delta / limit;
    return (1.f - fraction * fraction) * (eyeRange + travel) / (eyeRange + other);
}

// The guide stores receiver view depth and distance along the reflected
// ray. For a virtual image, project that distance onto the old view axis.
// Surface reprojection uses a zero scale, including for emission tags.
DXR_SHARED bool MatchesReflectionDepth(float receiver, float travel, float projected, float depthPerMetre)
{
    const float prior = receiver + travel * depthPerMetre;
    const float error = prior - projected;
    const float tolerance = projected > 4.f ? projected * 0.02f : 0.08f;
    return receiver > 0.f && error >= -tolerance && error <= tolerance;
}

// Only traced, rigid donors that contributed to the reconstructed colour
// have a positive distance. Select the nearest match, never average across
// two independently moving objects. Keep the first tap on an exact tie.
DXR_SHARED int FillMotionDonor(float travel, float a, float b, float c, float d)
{
    const float depths[4] = { a, b, c, d };
    float best = travel * 0.04f;
    if (best < 0.1f) best = 0.1f;
    int donor = -1;
#ifndef __cplusplus
    [unroll]
#endif
    for (int i = 0; i < 4; ++i)
    {
        float difference = depths[i] - travel;
        if (difference < 0.0f) difference = -difference;
        if (depths[i] > 0.0f && difference < best)
        {
            donor = i;
            best = difference;
        }
    }
    return donor;
}

// The adaptive contrast estimate needs a distinct sample at the far
// edge too. A one-pixel axis has no neighbour.
DXR_SHARED DXR_UINT ContrastNeighbour(DXR_UINT coordinate, DXR_UINT extent)
{
    return coordinate + 1u < extent ? coordinate + 1u : (coordinate ? coordinate - 1u : 0u);
}

// A single row avoids dummy groups in every indirect pass. Larger lists
// use the fixed pitch. In the single row case the Y term is always zero.
static DXR_SHARED const DXR_UINT TileRowPitch = 256u;

DXR_SHARED DXR_UINT TileDispatchWidth(DXR_UINT count)
{
    return count <= 65535u ? count : TileRowPitch;
}

DXR_SHARED DXR_UINT TileDispatchHeight(DXR_UINT count)
{
    return count <= 65535u ? 1u : (count + TileRowPitch - 1u) / TileRowPitch;
}

DXR_SHARED DXR_UINT TileListIndex(DXR_UINT groupX, DXR_UINT groupY)
{
    return groupY * TileRowPitch + groupX;
}

// The low byte retains the age and coarse flag used by Trace. Two
// more bits count consecutive clears, one for each history destination.
// Never reuse the count across a cut, missing dispatch or resize.
DXR_SHARED DXR_UINT PreviousTileState(DXR_UINT word, DXR_UINT frameIndex)
{
    return (word >> 10u) == ((frameIndex - 1u) & 0x003fffffu) ? word & 1023u : 0u;
}

DXR_SHARED DXR_UINT ClearedTileHistories(DXR_UINT prior)
{
    return prior >> 8u;
}

DXR_SHARED DXR_UINT NextTileState(DXR_UINT prior, DXR_UINT frameIndex, DXR_UINT occupiedFlags,
    bool trackAge, bool allowCoarse)
{
    DXR_UINT stamp = frameIndex << 10u;
    if (!(occupiedFlags & 1u))
        return stamp | ((ClearedTileHistories(prior) ? 2u : 1u) << 8u);
    if (!trackAge || (occupiedFlags & 3u) != 1u) return stamp;
    DXR_UINT age = prior & 127u;
    if (age < 127u) ++age;
    DXR_UINT coarse = occupiedFlags == 1u && age >= 6u && allowCoarse ? 128u : 0u;
    return stamp | age | coarse;
}

// Enumerate only the border of an 8x8 tile. Full rows above and below
// the tile precede the left and right strips alongside its eight rows.
struct TileBorderTap
{
    DXR_UINT x, y;
};

DXR_SHARED TileBorderTap ReflectionBorder(DXR_UINT index, DXR_UINT radius)
{
    DXR_UINT width = 8u + 2u * radius;
    DXR_UINT rows = 2u * radius * width;
    TileBorderTap tap = { 0u, 0u };
    if (index < rows)
    {
        tap.x = index % width;
        tap.y = index / width + (index >= radius * width ? 8u : 0u);
    }
    else
    {
        DXR_UINT column = (index - rows) % (2u * radius);
        tap.x = column + (column >= radius ? 8u : 0u);
        tap.y = radius + (index - rows) / (2u * radius);
    }
    return tap;
}

// The low 12 bits select columns and the next 12 select rows in the
// padded tile. An interior kernel never needs to request a border tap.
DXR_SHARED DXR_UINT FilterBorderMask(DXR_UINT x, DXR_UINT y)
{
    DXR_UINT footprint = (31u << x) | (31u << (12u + y));
    const DXR_UINT border = 0xc03u | (0xc03u << 12u);
    return (footprint & border) != 0u ? footprint : 0u;
}

DXR_SHARED DXR_UINT FilterTapMask(DXR_UINT x, DXR_UINT y)
{
    return (1u << x) | (1u << (12u + y));
}

// RayTracingQualityDisable (qualityFlags). Gaps belong to host-only options.
static DXR_SHARED const DXR_UINT DisableProbeReturn = 1u << 0;
static DXR_SHARED const DXR_UINT DisableVehicleTransmission = 1u << 1;
static DXR_SHARED const DXR_UINT DisableCloseReflection = 1u << 2;
static DXR_SHARED const DXR_UINT DisableLampRadius = 1u << 3;
static DXR_SHARED const DXR_UINT DisableFogScatter = 1u << 4;
static DXR_SHARED const DXR_UINT DisableWetFilm = 1u << 5;
static DXR_SHARED const DXR_UINT DisableTrackFoam = 1u << 6;
static DXR_SHARED const DXR_UINT DisableTriangleCache = 1u << 7;
static DXR_SHARED const DXR_UINT DisableSsrCoverage = 1u << 8;
static DXR_SHARED const DXR_UINT DisableSparseSampling = 1u << 9;
static DXR_SHARED const DXR_UINT DisableExtendedGI = 1u << 12;
static DXR_SHARED const DXR_UINT DisableGlossyTransfer = 1u << 13;
static DXR_SHARED const DXR_UINT DisablePairedSpotlights = 1u << 14;
static DXR_SHARED const DXR_UINT DisableLayeredGlass = 1u << 15;
static DXR_SHARED const DXR_UINT DisableGlassFocus = 1u << 16;
static DXR_SHARED const DXR_UINT DisableWetResponse = 1u << 17;
static DXR_SHARED const DXR_UINT DisableLightingReuse = 1u << 20;
static DXR_SHARED const DXR_UINT DisableAdaptiveGI = 1u << 21;
static DXR_SHARED const DXR_UINT DisableWorldBlockers = 1u << 22;
static DXR_SHARED const DXR_UINT DisablePairedQueues = 1u << 23;
static DXR_SHARED const DXR_UINT DisablePlainOpaque = 1u << 24;
static DXR_SHARED const DXR_UINT DisablePreparedReceivers = 1u << 25;
static DXR_SHARED const DXR_UINT DisableClusterCulling = 1u << 26;
static DXR_SHARED const DXR_UINT DisableContactGI = 1u << 28;
static DXR_SHARED const DXR_UINT DisablePaintGlassSky = 1u << 29;
static DXR_SHARED const DXR_UINT DisableVolumeRefinements = 1u << 30;

// RayTracingPerfDisable (disabledOptimizations). See RenderScene::PerfDisable.
static DXR_SHARED const DXR_UINT DisableEmptySegments = 1u << 0;
static DXR_SHARED const DXR_UINT DisableSort = 1u << 5;
static DXR_SHARED const DXR_UINT DisableSecondShadow = 1u << 8;
static DXR_SHARED const DXR_UINT DisableSparseLights = 1u << 12;
static DXR_SHARED const DXR_UINT DisableFogLights = 1u << 13;
static DXR_SHARED const DXR_UINT DisableFogBlockers = 1u << 14;
static DXR_SHARED const DXR_UINT DisableFogFilter = 1u << 15;
static DXR_SHARED const DXR_UINT DisableResolveTile = 1u << 16;
static DXR_SHARED const DXR_UINT DisableFilterTile = 1u << 17;
static DXR_SHARED const DXR_UINT DisableTemporalTile = 1u << 18;
static DXR_SHARED const DXR_UINT DisableSignWeights = 1u << 25;
static DXR_SHARED const DXR_UINT DisableLightingStores = 1u << 26;
static DXR_SHARED const DXR_UINT DisableLightingTaps = 1u << 27;

// passOptions.w
static DXR_SHARED const DXR_UINT HasSpray = 1u << 0;
static DXR_SHARED const DXR_UINT HasLayerHistory = 1u << 1;
static DXR_SHARED const DXR_UINT HasMedia = 1u << 2;
static DXR_SHARED const DXR_UINT HasMirrors = 1u << 3;
static DXR_SHARED const DXR_UINT HasLodTransitions = 16u;
static DXR_SHARED const DXR_UINT HasReceiverMaterials = 32u; // helper material and visibility UAV
static DXR_SHARED const DXR_UINT SunShadowPass = 64u;
static DXR_SHARED const DXR_UINT LocalShadowPass = 128u;
static DXR_SHARED const DXR_UINT HasReceiverMotion = 256u;
static DXR_SHARED const DXR_UINT HasStorefrontEmission = 512u;
static DXR_SHARED const DXR_UINT HasLocalShadowHistory = 1024u;
static DXR_SHARED const DXR_UINT HasSurfaceDispatch = 2048u;
static DXR_SHARED const DXR_UINT CaptureLensReport = 4096u;
static DXR_SHARED const DXR_UINT HasMaterialGuide = 8192u; // host material ID texture
static DXR_SHARED const DXR_UINT HasEnvironmentHistory = 16384u; // validated capture and foreground grid
static DXR_SHARED const DXR_UINT StoreGlassDistance = 32768u; // optional in-place glass history

static DXR_SHARED const DXR_UINT PartialReceiverMotion = 65536u;
static DXR_SHARED const DXR_UINT HasCurrentSceneMotion = 131072u;
static DXR_SHARED const DXR_UINT AdditiveSkyOutput = 262144u;
static DXR_SHARED const DXR_UINT HasSurfaceHistory = 524288u;
static DXR_SHARED const DXR_UINT HasFlashResolve = 1u << 20;
static DXR_SHARED const DXR_UINT QuarticLights = 1u << 21;
static DXR_SHARED const DXR_UINT SeparateGlossyGi = 1u << 22;
static DXR_SHARED const DXR_UINT DenoiseDiffuseGi = 1u << 23;
static DXR_SHARED const DXR_UINT NrdCheckerboard = 1u << 24;
static DXR_SHARED const DXR_UINT DenoiseSunShadow = 1u << 25;

// Matches NRD CheckerboardMode::BLACK: valid cells on even frames satisfy
// (x + y) % 2 == 0, flipping each frame. Noisy inputs pack into the left half.
DXR_SHARED bool NrdDiffuseActiveCell(DXR_UINT x, DXR_UINT y, DXR_UINT frameIndex)
{
    return ((x + y + frameIndex) & 1u) == 0u;
}

DXR_SHARED DXR_UINT NrdIncidentX(DXR_UINT x, bool checkerboard)
{
    return checkerboard ? (x >> 1u) : x;
}

// Conservative share of a DXR reflection already composited into sceneColor
// that direct surface shadows (sun, local, flash) must not darken.
DXR_SHARED float ReflectionShadowFloorWeight(float specIntensity, float gloss, float ndv)
{
    const float spec = specIntensity < 0.0f ? 0.0f : (specIntensity > 1.0f ? 1.0f : specIntensity);
    const float g = gloss < 0.0f ? 0.0f : (gloss > 1.0f ? 1.0f : gloss);
    const float c = ndv < 0.0f ? 0.0f : (ndv > 1.0f ? 1.0f : ndv);
    const float grazing = 1.0f - c;
    const float g2 = grazing * grazing;
    const float fresnel = g2 * g2 * grazing;
    const float lobe = g > fresnel ? g : fresnel;
    return spec * (0.20f + 0.80f * lobe);
}

// Guide Z is a positive hit distance, -1 for clear sky, or -2 for
// transient glow over native sky. The latter never borrows lamp history.
static DXR_SHARED const float SkyGlow = -2.f;

DXR_SHARED bool CanOverlaySky(DXR_UINT options, bool openSky, float transmission, bool pane)
{
    return (options & AdditiveSkyOutput) && openSky && transmission == 1.f && !pane;
}

DXR_SHARED DXR_UINT CurrentInstanceMotion(DXR_UINT options, DXR_UINT kind)
{
    return (options & HasCurrentSceneMotion) ? kind : 0u;
}

DXR_SHARED bool CanVerifyReceiverMotion(DXR_UINT options)
{
    return (options & (HasReceiverMotion | PartialReceiverMotion)) == HasReceiverMotion;
}

// Category zero is valid. A null SRV cannot establish that two pixels
// match or that a stationary receiver is not vehicle paint.
DXR_SHARED bool CanReuseReceiverLighting(DXR_UINT options)
{
    return (options & HasMaterialGuide) != 0u && CanVerifyReceiverMotion(options);
}

// A single colour can seed the next filter update, but gives no evidence
// of convergence. Both sentinels are exact in the RGBA16F history.
static DXR_SHARED const float MissingLightingSample = -1.f;
static DXR_SHARED const float InitialLightingSample = -0.5f;

DXR_SHARED bool HasLightingSample(float variance)
{
    return variance == InitialLightingSample || variance >= 0.f;
}

// The optional low-pressure phase and distant cells require a tighter
// noise bound. The absolute limit still applies without adaptive sampling.
DXR_SHARED bool StableLightingVariance(float variance, float peak, bool adaptive, bool convergedOnly)
{
    if (!(variance >= 0.f && variance < 0.0004f)) return false;
    if (!adaptive) return true;
    const float noise = 0.006f + 0.04f * peak;
    return variance <= (convergedOnly ? 1.f : 4.f) * noise * noise;
}

// Keep each structured UAV stride identical in C++ and HLSL.
#ifdef __cplusplus
using LightingRgb = float[3];
#else
#define LightingRgb float3
#endif
// Retain the exact pre-sort direction so shading and traversal agree
// even at grazing angles. Direct shadow passes need only the first two fields.
struct PreparedReceiver
{
    LightingRgb relative;
    LightingRgb normal;
    LightingRgb direction;
};

struct StorefrontLighting
{
    float shadow;
    LightingRgb absorption;
    DXR_UINT covered;
};

// Only cells with a covered pane need the two radiance terms.
struct StorefrontEmission
{
    LightingRgb nativeFill;
    LightingRgb area;
};

// Two drawn fills can reference the same emitter. Their tinted terms
// replace separate lights, but the pane itself emits only once. Average
// its two half-samples and fade it by the stronger replacement.
DXR_SHARED DXR_RGB StorefrontBase(DXR_RGB first, float firstBlend, DXR_RGB second, float secondBlend, DXR_UINT covered)
{
    if (firstBlend > 0.f && secondBlend > 0.f && (covered & (covered - 1u)) == 0u)
    {
        float blend = firstBlend > secondBlend ? firstBlend : secondBlend;
        return (first + second) * (0.5f * (1.f - blend));
    }
    return first * (1.f - firstBlend) + second * (1.f - secondBlend);
}

// A blocked sun ray has no glass contribution. Store either the scalar
// shadow and blocker class or three signed FP32 absorption channels.
// The local pass always finds its unchanged random state in word four.
struct SunLighting
{
    DXR_UINT redOrShadow;
    DXR_UINT greenOrBuilding;
    DXR_UINT blueOrTag;
    DXR_UINT shadowState;
};

// This integer cannot encode a finite blue channel. Glass focusing can
// produce negative absorption, so a sign bit alone cannot identify a hit.
static DXR_SHARED const DXR_UINT SunBlockerTag = 0xffffffffu;

DXR_SHARED SunLighting BlockedSunLighting(DXR_UINT shadowBits, bool building, DXR_UINT state)
{
    SunLighting result;
    result.redOrShadow = shadowBits;
    result.greenOrBuilding = building ? 1u : 0u;
    result.blueOrTag = SunBlockerTag;
    result.shadowState = state;
    return result;
}

DXR_SHARED SunLighting TransmittedSunLighting(DXR_UINT red, DXR_UINT green, DXR_UINT blue, DXR_UINT state)
{
    SunLighting result;
    result.redOrShadow = red;
    result.greenOrBuilding = green;
    // Keep an invalid input non-finite for the composition guard.
    result.blueOrTag = blue == SunBlockerTag ? 0x7fc00000u : blue;
    result.shadowState = state;
    return result;
}

struct LocalLighting
{
    LightingRgb localOcclusion;
    StorefrontLighting shop;
};

#ifdef __cplusplus
static_assert(sizeof(PreparedReceiver) == 36);
static_assert(sizeof(SunLighting) == 16);
static_assert(sizeof(LocalLighting) == 32);
static_assert(sizeof(StorefrontEmission) == 24);
#else
#undef LightingRgb
#endif

// Compare the radial distance of a homogeneous point with the centre
// layer. The squared bounds are common to all three bilinear neighbours.
DXR_SHARED bool ScreenLayerMatches(float lengthSquared, float w, float nearSquared, float farSquared)
{
    const float wSquared = w * w;
    return lengthSquared >= nearSquared * wSquared && lengthSquared <= farSquared * wSquared;
}

DXR_SHARED float ViewHistoryTrust(float cosine, float roughness)
{
    // Allow broader lobes to retain more history under parallax.
    const float loss = (1.f - cosine) / (0.005f + 0.075f*roughness*roughness);
    return loss >= 1.f ? 0.f : (loss > 0.f ? 1.f - loss : 1.f);
}

// Separate road cell sizes and the two screen HDR limiting rules.
DXR_SHARED DXR_UINT ScreenLightSalt(bool road, bool world)
{
    return (road ? 0x68bc21ebu : 0u) ^ (world ? 0x5719a2c3u : 0u);
}

// RebuiltLight uses different ambient and probe estimates for diffuse
// bounces and reflections. Glass also handles the local light tail separately.
DXR_SHARED DXR_UINT RebuiltLightSalt(bool reflection, bool storefront)
{
    return storefront ? 0x7d91386du : (reflection ? 0x7345a339u : 0xb9821e57u);
}

// A cache texel pair is published with two 32-bit exchanges. The stamp
// repeats the key tag. Screen cache entries have two spare bits for the
// low frame bits so a torn refresh of the same key can also be rejected.
static DXR_SHARED const DXR_UINT RadiancePeriod = 262143u;
DXR_SHARED DXR_UINT RadianceTime(DXR_UINT frameId)
{
    return frameId % RadiancePeriod + 1u;
}

// Directional highlights are unreliable in a cache keyed by position
// and normal alone. Fade them early, retaining the matte lifetime.
DXR_SHARED float ScreenCacheTrust(DXR_UINT age, DXR_UINT lifetime, float roughness)
{
    const float t = (roughness - 0.18f) * 2.5f;
    const float matte = t <= 0.f ? 0.f : (t < 1.f ? t : 1.f);
    const float limit = 5.f + (float(lifetime)-5.f)*matte;
    const float fade = 3.f * (1.f - float(age)/limit);
    return fade <= 0.f ? 0.f : (fade < 1.f ? fade : 1.f);
}

DXR_SHARED DXR_UINT ScreenRadianceTag(DXR_UINT key, DXR_UINT timeCode)
{
    return (key >> 20u) | ((timeCode & 3u) << 12u);
}

DXR_SHARED bool ValidRadiance(DXR_UINT packed, DXR_UINT stamp, DXR_UINT tag, DXR_UINT now, DXR_UINT lifetime)
{
    DXR_UINT stored = stamp >> 14u;
    return stored && now >= stored && now-stored <= lifetime &&
        (stamp & 16383u) == tag && (packed >> 18u) == tag;
}

// Smooth receivers bypass the spatial filter. Keep their own normal when
// reconstructing a missing ray and reject taps across a crease.
DXR_SHARED bool PreserveFillNormal(float roughness, DXR_UINT disabled)
{
    return roughness < 0.25f && !(disabled & DisableCloseReflection);
}

DXR_SHARED bool CompatibleFillNormal(float alignment)
{
    return alignment >= 0.92f;
}

DXR_SHARED bool CheckerHole(DXR_UINT x, DXR_UINT y, DXR_UINT frameId)
{
    return ((x ^ y ^ frameId) & 1u) != 0u;
}

// Give both checker phases a chance to find a narrow light on the
// unperturbed coat ray before rotating the sample to another pixel.
DXR_SHARED bool CoatCentrePhase(DXR_UINT x, DXR_UINT y, DXR_UINT frameId, bool checker)
{
    const DXR_UINT phase = checker ? frameId >> 1u : frameId;
    return ((x + 2u*y + phase) & 3u) == 0u;
}

static DXR_SHARED const float ReflectionVarianceMin = 0.10f;
static DXR_SHARED const float WorldEnvironmentRoughnessMin = 0.22f;

// Below the variance threshold an adaptive ray is always urgent and
// never competes for the wave budget. Vehicle coats and the environment
// shortcut can still consume the previous geometry independently.
DXR_SHARED bool CanSkipReflectionSchedule(bool adaptive, bool vehicle, float rough)
{
    return adaptive && !vehicle && rough < ReflectionVarianceMin && rough < WorldEnvironmentRoughnessMin;
}

DXR_SHARED bool NeedsFixedEmitterHistory(bool hole, bool forcedMirror, float coat, bool centre)
{
    // An emitter can change either the sampling decision or the direction
    // of an already scheduled ray. A forced mirror has no scatter.
    return !forcedMirror && (hole || (coat > 0.f && !centre));
}

// Only odd/odd checker holes have four diagonal 2x2 anchors. Restrict
// the fallback to mixed sampling rates and a known receiver normal.
DXR_SHARED bool RetryCheckerFill(DXR_UINT x, DXR_UINT y, int stride, bool preserve, bool sparseNeighbour)
{
    return stride == 1 && (x & y & 1u) != 0u && preserve && sparseNeighbour;
}

// Two words per rotating lighting owner. Never compare TLAS indices
// across frames. The material slot is the resident base texture, if any.
DXR_SHARED DXR_UINT ReceiverCells(DXR_UINT width, DXR_UINT height)
{
    return ((width + 1u) >> 1u) * ((height + 1u) >> 1u);
}

// Two additional planes store local RGB occlusion and ambient occlusion
// in alternating frames. Current and reprojected cells never alias.
DXR_SHARED DXR_UINT VisibilityOffset(DXR_UINT count, DXR_UINT parity)
{
    return count * (2u + (parity & 1u));
}

DXR_SHARED float BlockedChannel(float value, float peak)
{
    return value > 0.0f && peak > 0.0f ? value / peak : 0.0f;
}

static DXR_SHARED const float AmbientRayReach = 1.8f;
static DXR_SHARED const float AmbientRayLoss = 0.35f;
static DXR_SHARED const float AmbientContactLoss = 0.14f;

// The signed angle of the open horizon is shared by the two half slices.
// acos(-s) - acos(h) = asin(s) + asin(h). Keep the projected normal in
// the original basis so the integral needs no final length correction.
#ifdef __cplusplus
inline float ContactHalfLoss(float h, float facing, float side, float normalAngle)
{
    using std::asin;
    using std::sqrt;
#else
float ContactHalfLoss(float h, float facing, float side, float normalAngle)
{
#endif
    float arc = normalAngle + asin(h);
    float loss = facing * h * h + side * (arc + h * sqrt(1.f - h * h));
    return loss > 0.f ? 0.5f * loss : 0.f;
}

#ifdef __cplusplus
inline float ContactSliceLoss(float left, float right, float facing, float side, float sinN)
{
    using std::asin;
#else
float ContactSliceLoss(float left, float right, float facing, float side, float sinN)
{
    [branch]
#endif
    if (left <= -sinN && right <= sinN) return 0.f;
    float angle = asin(sinN);
    float a = left > -sinN ? ContactHalfLoss(left,facing,side,angle) : 0.f;
    float b = right > sinN ? ContactHalfLoss(right,facing,-side,-angle) : 0.f;
    return a + b;
}

// The host may already have removed more ambient light than even
// a face-on contact at zero distance. GI and emitters share longer rays.
DXR_SHARED bool NeedsDiffuseRay(float reach, float visibility, float contactFade)
{
    if (reach > AmbientRayReach) return true;
    return reach > 0.f && AmbientRayLoss + AmbientContactLoss * contactFade > 1.f - visibility;
}

// Keep the stronger estimate of the same contact. The host may have
// already multiplied the ambient term by a visibility below one.
DXR_SHARED float ResidualOcclusion(float rayLoss, float horizonLoss, float visibility)
{
    float loss = rayLoss > horizonLoss ? rayLoss : horizonLoss;
    float remaining = loss - (1.0f - visibility);
    return remaining > 0.0f ? remaining / (visibility > 0.01f ? visibility : 0.01f) : 0.0f;
}

// Jimenez et al. multi-bounce fit, as in the host GTAO pass. Return
// a loss so the estimate can never add light to an unoccluded receiver.
DXR_SHARED float AmbientBounceLoss(float loss, float albedo)
{
    float v = 1.0f - loss;
    float a = 2.0404f * albedo - 0.3324f;
    float b = -4.7951f * albedo + 0.6417f;
    float c = 2.7552f * albedo + 0.6903f;
    float corrected = 1.0f - ((v * a + b) * v + c) * v;
    return corrected < 0.0f ? 0.0f : corrected < loss ? corrected : loss;
}

static DXR_SHARED const DXR_UINT EmissiveReceiverBit = 1u << 15u;

// Lighting history shares a signed half between luminance and the host
// material class. In a normal half promoted to float, mantissa bits 13..15
// survive the round trip. Round the remaining seven bits before tagging.
// Keep black in the normal range and reserve the sign for a sun blocker.
DXR_SHARED DXR_UINT LightingHistoryWord(DXR_UINT lumaBits, DXR_UINT category)
{
    DXR_UINT magnitude = lumaBits & 0x7fffffffu;
    if (magnitude >= 0x7f800000u) return 0x7f800000u;
    DXR_UINT rounded = (magnitude + 0x8000u) & 0xffff0000u;
    if (rounded < 0x38800000u) rounded = 0x38800000u; // 2^-14
    if (rounded > 0x477f0000u) rounded = 0x477f0000u; // 65280
    return rounded | ((category & 7u) << 13u);
}

DXR_SHARED DXR_UINT LightingHistoryClass(DXR_UINT word)
{
    return (word >> 13u) & 7u;
}

DXR_SHARED DXR_UINT LightingLumaBits(DXR_UINT word)
{
    return word & 0x7fff0000u;
}

// Signed distance from the already rounded cell to the projected tap.
// At an exact centre the comparison path still visits the upper neighbour.
DXR_SHARED int LightingHistoryOffset(int flip, float delta)
{
    return flip ? (delta < 0.f ? -1 : 1) : 0;
}

DXR_SHARED DXR_UINT ReceiverIdentity(DXR_UINT instanceId, DXR_UINT diffuseSlot, bool emissive)
{
    return (instanceId & 32767u) | (emissive ? EmissiveReceiverBit : 0u) | (diffuseSlot << 16u);
}

DXR_SHARED bool ReceiverHasEmission(DXR_UINT identity)
{
    return (identity & EmissiveReceiverBit) != 0u;
}

// Keep coplanar pieces of one textured surface continuous. Two absent
// textures do not establish a match, and emission is instance-specific.
DXR_SHARED bool SameReceiverMaterial(DXR_UINT owner, DXR_UINT tap)
{
    return owner == tap || ((owner >> 16u) != 0u && !ReceiverHasEmission(owner | tap) &&
        (owner >> 16u) == (tap >> 16u));
}

// Match ApplyPbrCodes. Code zero keeps the default and one multiplies
// by zero. Procedural profiles use the middle byte for a wetness limit.
DXR_SHARED bool PbrMapAffectsFinish(DXR_UINT packed)
{
    const DXR_UINT profile = (packed >> 24u) & 7u;
    return (packed & 255u) > 1u ||
        ((profile == 0u || profile > 4u) && ((packed >> 8u) & 255u) > 1u);
}

// A planar patch can share geometry and a constant finish. Texture
// coordinates belong to individual hits, even on a perfectly flat wall.
DXR_SHARED bool ShareReceiverMaterial(DXR_UINT identity, bool hasDiffuse, DXR_UINT finishSlot)
{
    return !ReceiverHasEmission(identity) && !finishSlot && (hasDiffuse || !(identity >> 16u));
}

// Quantized HDR triples for the sharp reflection layer and solid emitters.
DXR_SHARED DXR_UINT CacheHdrWord(DXR_UINT r, DXR_UINT g, DXR_UINT b)
{
    return r | (g << 10u) | (b << 20u);
}

DXR_SHARED DXR_UINT ReceiverFinish(DXR_UINT rgb565, DXR_UINT rough, DXR_UINT metal, DXR_UINT spec)
{
    return (rgb565 & 65535u) | ((rough & 31u) << 16u) | ((metal & 31u) << 21u) | ((spec & 63u) << 26u);
}

DXR_SHARED float ReceiverDiffuseWeight(float rough, float metal, float spec)
{
    // A rough dielectric still receives diffuse light. Protect polished
    // specular highlights and keep diffuse transfer off pure conductors.
    return (1.0f - metal) * (1.0f - (1.0f - rough) * spec);
}

// The cosine and emitter proposals must cover the same segment.
static DXR_SHARED const float DiffuseRayMin = 0.035f;
static DXR_SHARED const float EmitterReach = 16.0f;

// Edited area lights trace their own connections. Only a diffuse
// bounce or an actual emissive mesh needs a long hemisphere ray.
DXR_SHARED float DiffuseReach(bool ao, bool gi, bool emissive, bool hasMeshes)
{
    if (gi || (emissive && hasMeshes)) return EmitterReach;
    return ao ? AmbientRayReach : 0.0f;
}

DXR_SHARED bool EmissiveReceiver(bool enabled, bool hasMeshes, DXR_UINT areas)
{
    return enabled && (hasMeshes || areas != 0u);
}

// Resolve writes the cleaned centre to the previous lighting UAV only
// for sampled sources. CPU ping-pong must use exactly the same predicate.
DXR_SHARED bool FiltersLightingOutliers(DXR_UINT mask, DXR_UINT areas)
{
    return (mask & FlagDiffuseGI) ||
        EmissiveReceiver((mask & FlagEmissive) != 0u,(mask & FlagHasEmissive) != 0u,areas);
}

DXR_SHARED bool UsesIndirectLighting(DXR_UINT mask, DXR_UINT areas)
{
    return (mask & FlagProbes) || FiltersLightingOutliers(mask,areas);
}

// A direct-only frame can publish valid shadow history while leaving
// the short colour buffers untouched. Seed them on the first frame back.
static DXR_SHARED const DXR_UINT SeedShortLighting = 1u;
static DXR_SHARED const DXR_UINT ReuseShortLighting = 2u;
DXR_SHARED DXR_UINT ShortLightingMode(bool active, bool previous)
{
    return active ? (previous ? ReuseShortLighting : SeedShortLighting) : 0u;
}

// Resolve can skip its whole shared footprint when classification
// cannot produce a LightSurface. Flashes still have their own receivers.
DXR_SHARED bool HasIndirectReceivers(DXR_UINT mask, DXR_UINT areas)
{
    return (mask & FlagAmbientOcclusion) || UsesIndirectLighting(mask,areas);
}

DXR_SHARED bool HasLightingReceivers(DXR_UINT mask, DXR_UINT areas, float intensity, DXR_UINT passes)
{
    return ((mask & FlagSunShadows) && intensity > 0.0f) ||
        ((mask & FlagLocalShadows) && (passes & LocalShadowPass)) || HasIndirectReceivers(mask,areas);
}

// Only the half-resolution pass can publish receiver history. Flashes
// use full-resolution depth and normals even without any such receivers.
DXR_SHARED DXR_UINT SurfaceFrameOptions(DXR_UINT mask, DXR_UINT areas, float intensity,
    DXR_UINT passes, DXR_UINT flashes, bool previous)
{
    DXR_UINT options = flashes && (mask & FlagLocalShadows) ? HasFlashResolve : 0u;
    if (HasLightingReceivers(mask,areas,intensity,passes))
        options |= HasSurfaceDispatch | (previous ? HasSurfaceHistory : 0u);
    return options;
}

DXR_SHARED bool KeepLodSample(DXR_UINT surface, DXR_UINT draw)
{
    if (!(surface & 1024u)) return true;
    bool detail = draw < ((surface >> 16u) & 255u);
    return (surface & 512u) ? !detail : detail;
}

static DXR_SHARED const float ShadowRayMin = 0.04f;

// Only interior hits can replace a hardware visibility query. Keep the
// existing near guard for short secondary biases and honor longer ones.
DXR_SHARED bool InsideShadowSegment(float t, float minT, float limit)
{
    float start = minT < ShadowRayMin ? ShadowRayMin : minT;
    return t > start + 0.015f && t < limit - 0.015f;
}

// Stagger refreshes across 8x8 receiver tiles. Both the full lighting
// shortcut and the sun pass must respect the same refresh phase.
DXR_SHARED DXR_UINT SunShadowPhase(DXR_UINT frameId, DXR_UINT cellX, DXR_UINT cellY)
{
    return (frameId + (cellX >> 3u) + 2u*(cellY >> 3u)) & 3u;
}

DXR_SHARED bool CanSkipSunPass(float distanceToEye, DXR_UINT phase)
{
    // Phase two requires a separate four-tap building check in the sun pass.
    return distanceToEye >= 18.f && (phase & 1u) != 0u;
}

// Phase zero always traces. Only a stable, distant interior of a
// building shadow may extend a verified result across two extra phases.
DXR_SHARED bool FarShadowReuse(float depth, float motionSq, DXR_UINT category)
{
    return depth >= 36.f && motionSq <= 0.25f && category != 2u;
}

DXR_SHARED float ShadowHistoryWeight(float speed, float edge)
{
    const float t = (speed-0.75f)/4.25f;
    const float moving = t <= 0.f ? 0.f : (t < 1.f ? t : 1.f);
    return 1.f - (0.55f + 0.43f*moving)*edge;
}

// Each hint is one plus a two-bit face index and a 15-bit instance
// index. The final face of instance 32767 therefore needs bit 17 too.
// Keep the low halves of both local keys in word zero, the sun and the
// two high pairs in word one. Zero always means no candidate.
static DXR_SHARED const DXR_UINT ShadowKeyMask = 0x3ffffu;

DXR_SHARED DXR_UINT UpdateSunKey(DXR_UINT high, DXR_UINT sun)
{
    return (high & ~ShadowKeyMask) | (sun & ShadowKeyMask);
}

DXR_SHARED DXR_UINT LocalShadowKeys(DXR_UINT first, DXR_UINT second)
{
    return (first & 65535u) | ((second & 65535u) << 16u);
}

DXR_SHARED DXR_UINT SunAndLocalHigh(DXR_UINT sun, DXR_UINT first, DXR_UINT second)
{
    return (sun & ShadowKeyMask) | (((first >> 16u) & 3u) << 18u) | (((second >> 16u) & 3u) << 20u);
}

DXR_SHARED DXR_UINT LocalShadowKey(DXR_UINT low, DXR_UINT high, DXR_UINT index)
{
    return ((low >> (16u * index)) & 65535u) | (((high >> (18u + 2u * index)) & 3u) << 16u);
}

// Keep small masked features sharp and cap the footprint at a 4x4
// texel area. Invalid or absent density falls back to the base level.
static DXR_SHARED const DXR_UINT MaxCutoutMip = 2u;

DXR_SHARED float CutoutLod(float projected)
{
    return !(projected > 0.5f) ? 0.0f : projected >= MaxCutoutMip + 0.5f ? float(MaxCutoutMip) : projected - 0.5f;
}

static DXR_SHARED const DXR_UINT LightFlagSpot = 1u;
static DXR_SHARED const DXR_UINT LightFlagFill = 2u;
static DXR_SHARED const DXR_UINT LightFlagEmergency = 16u;
static DXR_SHARED const DXR_UINT LightFlagWindow = 32u;
static DXR_SHARED const DXR_UINT LightFlagOutdoorFill = 128u;
static DXR_SHARED const DXR_UINT LightFlagOccludeFill = 1024u;
static DXR_SHARED const DXR_UINT LightFlagWrappedFill = 2048u;
static DXR_SHARED const DXR_UINT LightFlagAsymmetricBeam = 4096u;

DXR_SHARED float BeamWeight(float cutoff, float lobeSum)
{
    return 1.f + 0.75f * (cutoff * (0.72f + 0.28f * lobeSum) - 1.f);
}

DXR_SHARED bool UsesSpotCone(DXR_UINT kind, float fillSlope)
{
    if (!(kind & LightFlagSpot) || (kind & (LightFlagWindow | LightFlagOutdoorFill))) return false;
    return !(kind & LightFlagFill) || (fillSlope > 0.f && !(kind & LightFlagWrappedFill));
}

// Cluster culling bounds only the forward hemisphere. A wider cone
// still shades by direction but its cluster membership is spherical.
DXR_SHARED bool ClusterUsesCone(DXR_UINT kind, float fillSlope, float outer, bool refine)
{
    return refine && outer >= 0.f && UsesSpotCone(kind,fillSlope);
}

DXR_SHARED float SpotConeWeight(float alignment, float outer, float inner)
{
    const float span = inner - outer;
    const float weight = (alignment - outer) / (span > 1e-4f ? span : 1e-4f);
    return weight <= 0.f ? 0.f : (weight >= 1.f ? 1.f : weight);
}

DXR_SHARED float ClippedFillWeight(float range, float cosine, float slope)
{
    const float radial = 1.5f * range * range - 0.5f;
    const float angular = 1.f + (cosine - 1.f) * slope;
    return radial > 0.f && angular > 0.f ? radial * (angular < 1.f ? angular : 1.f) : 0.f;
}

// The clipped quadratic lobe vanishes at d^2/r^2 = 1 - sqrt(1/3).
// Window and outdoor fills also feed separate visibility paths.
DXR_SHARED bool ShortLightBounds(DXR_UINT kind, bool refine)
{
    const DXR_UINT fills = LightFlagFill | LightFlagWrappedFill | LightFlagWindow | LightFlagOutdoorFill | LightFlagOccludeFill;
    return (kind & LightFlagSpot) || (refine && (kind & fills) == LightFlagFill);
}

DXR_SHARED bool QuarticLight(DXR_UINT kind, bool enabled)
{
    return enabled && !(kind & LightFlagFill);
}

// The range term is 1 - d^2/r^2. The quartic lobe vanishes at the
// fourth root of 0.1. Round the early rejection threshold down.
DXR_SHARED bool InApertureRange(DXR_UINT kind, float range, bool quartic = false)
{
    const float limit = QuarticLight(kind,quartic) ? 0.56234f : ((kind & LightFlagSpot) ? 0.57735f : 0.0f);
    return range > limit;
}

DXR_SHARED float DirectRangeWeight(DXR_UINT kind, float range, bool quartic)
{
    const float d = range * range;
    const float power = QuarticLight(kind,quartic) ? (d*d - 0.1f) * (1.f/0.9f) :
        ((kind & LightFlagSpot) ? 1.5f*d - 0.5f : d);
    return power > 0.f ? power : 0.f;
}

// Conservative cluster bounds in squared units of light radius.
DXR_SHARED float LightRangeSquared(DXR_UINT kind, bool refine, bool quartic)
{
    return QuarticLight(kind,quartic) ? 0.438f : (ShortLightBounds(kind,refine) ? 0.423f : 1.0001f);
}

DXR_SHARED bool PairedSpot(DXR_UINT kind, float halfSpacing, float horizontalSquared)
{
    return (kind & (LightFlagSpot | LightFlagFill | LightFlagEmergency)) == LightFlagSpot &&
        halfSpacing > 0.0f && horizontalSquared > 1e-6f;
}

// The host has already lit the receiver once. Split that energy between
// the apertures, folding a sub-threshold secondary contribution into the
// stronger one. Return the weaker fraction after ordering the targets.
DXR_SHARED float WeakerAperture(float stronger, float weaker, float power)
{
    if (!(weaker > 0.0f) || !(stronger >= weaker)) return 0.0f;
    float share = weaker / (stronger + weaker);
    return power * share >= 0.002f ? share : 0.0f;
}

// Low eight bits describe all lights for reflected and diffuse hits.
// The next eight select words that can affect primary shadow receivers.
// Window fills have a separate visibility test even when tagged as fills.
DXR_SHARED bool PrimaryShadowLight(DXR_UINT lightFlags)
{
    return !(lightFlags & LightFlagEmergency) && (!(lightFlags & LightFlagFill) ||
        (lightFlags & (LightFlagWindow | LightFlagOutdoorFill | LightFlagOccludeFill)));
}

// Build and address both cluster resolutions from the same world anchor.
// Small camera movements within one metre band leave membership unchanged.
#ifdef __cplusplus
inline float ClusterHeight(float eyeZ)
{
    using std::floor;
#else
float ClusterHeight(float eyeZ)
{
#endif
    return floor(eyeZ) + 0.5f;
}

DXR_SHARED DXR_UINT ClusterWordFlags(DXR_UINT word, DXR_UINT mask, DXR_UINT eligible)
{
    return ((mask & eligible) ? 0x101u : 1u) << word;
}

DXR_SHARED DXR_UINT ClusterWords(DXR_UINT header, bool primary)
{
    return (header >> (primary ? 8u : 0u)) & 255u;
}

// Each 24 m cell has up to eight words of 32 lamps in submission order.
DXR_SHARED DXR_UINT AllLightWords(DXR_UINT count)
{
    return (1u << ((count + 31u) / 32u)) - 1u;
}

DXR_SHARED DXR_UINT UnpackLightWords(DXR_UINT packed, DXR_UINT cell)
{
    return (packed >> (8u * (cell & 3u))) & 255u;
}

// A single emitter hit can outweigh every other tap on a narrow receiver.
// Require independent evidence even there, especially before excluding two
// peaks. Diffuse-only lighting keeps its original majority requirement.
DXR_SHARED bool ResolveHasSupport(float remaining, float excluded, bool pair, bool emitters)
{
    if (emitters) return remaining > (pair ? 0.25f : 0.05f);
    return remaining > (pair ? 1.0f : 0.6f) && remaining > excluded;
}

// The activity mask and both resolve paths must agree on the lowest
// possible limit for positive light on a dark receiver.
DXR_SHARED float ResolveNoiseFloor(bool emitters)
{
    return emitters ? 0.01f : 0.03f;
}

// The bilateral resolve uses a fixed sixteenth power on a clamped cosine.
DXR_SHARED float ResolveNormalWeight(float alignment)
{
    const float squared = alignment * alignment;
    const float fourth = squared * squared;
    const float eighth = fourth * fourth;
    return eighth * eighth;
}

DXR_SHARED float ResolvePlaneScale(float depth)
{
    const float span = depth * 0.005f;
    return 2.0f / (span > 0.05f ? span : 0.05f);
}

// The interior 4x4 cells start one row and one column into the tile.
DXR_SHARED DXR_UINT ResolveCentreIndex(DXR_UINT cellX, DXR_UINT cellY)
{
    return 7u + (cellX & 3u) + 6u * (cellY & 3u);
}

// A 6x6 tile includes a one-cell halo. Each tap contributes only to
// owners whose 3x3 neighbourhood contains it. Owners use row-major bits.
DXR_SHARED DXR_UINT ResolveOwners(DXR_UINT x, DXR_UINT y)
{
    DXR_UINT columns = ((7u << x) >> 2u) & 15u;
    DXR_UINT rows = (0xfffu << (4u * y)) >> 8u;
    return (columns * 0x1111u) & rows;
}

// Filter both halves with the same owner bit. A direct dispatch has
// no activity mask and always evaluates the complete neighbourhood.
DXR_SHARED DXR_UINT ResolveOwnerActivity(DXR_UINT mask, DXR_UINT cellX, DXR_UINT cellY)
{
    const DXR_UINT bit = (cellX & 3u) + 4u * (cellY & 3u);
    return mask & (0x10001u << bit);
}

// SSR uses floor(extent/2), unlike the lighting grid. Clamp the
// centre before adding a neighbour or offsetting into the shared tile.
DXR_SHARED DXR_UINT SsrGuideAxis(DXR_UINT pixel, DXR_UINT extent)
{
    const DXR_UINT size = extent > 1u ? extent >> 1u : 1u;
    const DXR_UINT coord = pixel >> 1u;
    return coord < size ? coord : size - 1u;
}

DXR_SHARED DXR_UINT SsrTileAxis(DXR_UINT pixel, DXR_UINT extent)
{
    return SsrGuideAxis(pixel,extent) - SsrGuideAxis(pixel & ~7u,extent);
}

// A half-resolution resolve samples the full DXR image bilinearly. On
// an odd axis cell c projects to 2c + 1 + (c + 0.5) / floor(extent/2).
// Its right tap can reach pixel 2c + 2 in the next cell. The unpaired
// last pixel already belongs to the final cell.
DXR_SHARED bool SsrPreviousCellTap(DXR_UINT pixel, DXR_UINT extent)
{
    return (extent & 1u) && !(pixel & 1u) && pixel > (extent >> 1u) + 1u && pixel + 1u < extent;
}

DXR_SHARED bool SsrNeedsDiagonal(DXR_UINT x, DXR_UINT y, DXR_UINT width, DXR_UINT height)
{
    return SsrPreviousCellTap(x,width) && SsrPreviousCellTap(y,height);
}

// On an odd axis the bilinear footprint shifts left by up to half
// a texel. At the final pixel both taps clamp to the same edge.
DXR_SHARED int SsrGuideStep(DXR_UINT pixel, DXR_UINT extent)
{
    if (extent & 1u)
    {
        if (pixel + 1u == extent) return 0;
        if (pixel >= (extent >> 1u)) return -1;
    }
    return (pixel & 1u) ? 1 : -1;
}

// Return the row-major pixel inside an 8x8 group. Pack all sixteen
// lighting owners together, starting with the four plane witnesses.
DXR_SHARED DXR_UINT ClassifyPixel(DXR_UINT lane, DXR_UINT phase)
{
    DXR_UINT corner = (lane >> 4u) ^ (phase & 3u);
    DXR_UINT x = ((lane & 1u) << 2u) | ((lane & 4u) >> 1u) | (corner & 1u);
    DXR_UINT y = ((lane & 2u) << 1u) | ((lane & 8u) >> 2u) | (corner >> 1u);
    return x + y * 8u;
}

// A lighting-only group takes just the 16 owners from each of four
// adjacent 8x8 tiles. Keep the 16 plane witnesses in the first lanes.
DXR_SHARED DXR_UINT ClassifyLightingPixel(DXR_UINT lane, DXR_UINT phase)
{
    const DXR_UINT owner = ClassifyPixel(lane >> 2u,phase);
    const DXR_UINT x = (owner & 7u) + ((lane & 1u) << 3u);
    const DXR_UINT y = (owner >> 3u) + ((lane & 2u) << 2u);
    return x + y * 16u;
}

// The final cell has one sample on an odd axis, regardless of phase.
// Use the same coordinate for sparse writes and all lighting reads.
DXR_SHARED DXR_UINT LightingSampleAxis(DXR_UINT cell, DXR_UINT extent, DXR_UINT phase)
{
    DXR_UINT samplePixel = cell * 2u + (phase & 1u);
    return samplePixel < extent ? samplePixel : extent - 1u;
}

// ClassifyPixel uses lane bits 4 and 5 to flip the lighting phase in
// X and Y. The unpaired pixel on an odd edge owns either phase. Rounding
// an even extent down to even leaves the exception outside the viewport.
// The compact lighting dispatch already contains only owners.
DXR_SHARED bool ClassifyOwner(DXR_UINT lane, bool reflections, DXR_UINT x, DXR_UINT y,
    DXR_UINT width, DXR_UINT height)
{
    return !reflections || ((!(lane & 16u) || x == (width & ~1u)) &&
                            (!(lane & 32u) || y == (height & ~1u)));
}

DXR_SHARED bool ClassifyAnchor(DXR_UINT lane, bool reflections)
{
    return lane < (reflections ? 4u : 16u);
}

DXR_SHARED DXR_UINT ClassifyPatch(DXR_UINT x, DXR_UINT y)
{
    return ((x >> 2u) & 3u) | (y & 12u);
}

DXR_SHARED DXR_UINT SurfaceWords(DXR_UINT width, DXR_UINT height, bool reflections)
{
    return reflections ? width * height : ReceiverCells(width,height);
}

DXR_SHARED DXR_UINT SurfaceWord(DXR_UINT x, DXR_UINT y, DXR_UINT width, bool reflections)
{
    return reflections ? y * width + x : (y >> 1u) * ((width + 1u) >> 1u) + (x >> 1u);
}

// Keep the near field exact. Fade radiance later than geometry, but reach
// the same background at the trace limit. Opacity is the full air column.
static DXR_SHARED const float InsetClearFraction = 0.60f;

DXR_SHARED float InsetVisibility(float distanceHit, float limit, float opacity, bool emitter)
{
    float start = limit * (emitter ? 0.75f : InsetClearFraction);
    if (distanceHit >= limit) return 0.0f;
    if (distanceHit <= start) return 1.0f;
    float t = (distanceHit-start)/(limit-start);
    float fade = t*t*(3.0f-2.0f*t);
    return (1.0f-fade)*(1.0f-opacity*fade);
}

// Distances are in metres. Clamp both the depth search and its growth
// with distance so neighbouring sheets cannot share a broad interval.
DXR_SHARED float ReceiverTolerance(float distanceToEye)
{
    float radius = distanceToEye * 0.003f;
    return radius < 0.025f ? 0.025f : radius > 0.15f ? 0.15f : radius;
}

// Keep subpixel offsets near the camera until a world-space query needs
// the eye translation. Screen contact tests consume this point directly.
DXR_SHARED DXR_RGB RelativeLightingOrigin(DXR_RGB relative, DXR_RGB n, float distanceToEye)
{
    const float bias = distanceToEye * 0.001f;
    return relative + n * (bias > 0.035f ? bias : 0.035f);
}

// Both the classifier and the history budget must follow the same
// distance ramp as fresh lighting, including full-resolution flashes.
DXR_SHARED float LightingFadeStart(float pressure) { return 65.0f - 30.0f * pressure; }
DXR_SHARED float LightingRange(float pressure) { return 100.0f - 40.0f * pressure; }

DXR_SHARED DXR_UINT ReceiverMask(float distanceToEye, float pressure, bool reflection, bool lighting)
{
    if (!(distanceToEye > 0.01f)) return 0u;
    return (reflection && distanceToEye < 45.0f ? ReflectSurface : 0u) |
           (lighting && distanceToEye < LightingRange(pressure) ? LightSurface : 0u);
}

// Bound the reflection gloss before reading depth, normals or material ID.
// A zero profile leaves the host's gloss unchanged.
DXR_SHARED float FinishGlossBound(float gloss, float specular, float minimumGloss,
    float maskStart, float inverseWidth, float peak)
{
    if (gloss < minimumGloss || gloss >= peak || specular <= maskStart) return gloss;
    const float weight = (specular - maskStart) * inverseWidth;
    return gloss + (peak - gloss) * (weight < 1.f ? weight : 1.f);
}

DXR_SHARED bool VerticalFinishApplies(float normalZ, float material)
{
    return normalZ > -0.15f && normalZ < 0.15f && material < (0.5f / 255.f);
}

// SSR_PS can prefer a ray across the full height of a polished facade.
// Include the entire transition even if the screen trace reports a hit.
DXR_SHARED bool MayNeedFacadeRay(float gloss, float finished)
{
    return finished > gloss && finished > 0.78f;
}

DXR_SHARED bool NeedsFacadeRay(float gloss, float finished, float distanceToEye)
{
    return MayNeedFacadeRay(gloss,finished) && distanceToEye < 12.f;
}

// Wet and vertical surfaces still need a normal test after this cheap upper bound.
DXR_SHARED bool MayReflect(float specular, float visibility, float gloss, float cutoff, float wetness)
{
    return specular >= (0.5f / 255.0f) && visibility >= (0.5f / 255.0f) &&
        (gloss > cutoff || (wetness > 0.0f && gloss > 0.20f));
}

// Keep lighting-only requests independent of host gloss. In particular
// SSR-covered pixels may have evaluated roughness without needing DXR.
DXR_SHARED DXR_UINT ReceiverRequest(DXR_UINT consumers, DXR_UINT roughnessByte)
{
    return (consumers & ReflectSurface) ? consumers | ((roughnessByte & 255u) << 22u) : consumers;
}

// A plane witness is only valid on a small, well aligned patch.
DXR_SHARED bool SameReceiverPlane(float alignment, float separation, float radiusSquared)
{
    return alignment > 0.992f && separation < 0.012f && radiusSquared < 0.0625f;
}

// Distance-scaled planar sharing for normal-mapped static roads and walls.
DXR_SHARED bool SameReceiverPlaneAt(float alignment, float separation, float radiusSquared, float distanceToEye)
{
    const float maxSeparation = distanceToEye > 12.0f ? 0.012f + (distanceToEye - 12.0f) * 0.0015f : 0.012f;
    const float maxRadius = distanceToEye > 6.0f ? 0.25f + (distanceToEye - 6.0f) * 0.025f : 0.25f;
    return alignment > 0.94f && separation < maxSeparation && radiusSquared < maxRadius * maxRadius;
}

// Screen-space shoreline foam only belongs on static terrain and structures,
// not peds (1), vehicles (2) or foliage (3).
DXR_SHARED bool WaterShoreMaterial(DXR_UINT category)
{
    const DXR_UINT id = category & 7u;
    return id != 1u && id != 2u && id != 3u;
}

// One sampled attempt marks bit 0, any visible guide marks bit 1. Age
// only on observed misses. Idle tiles recover instead of going stale.
DXR_SHARED DXR_UINT GuideMissAge(DXR_UINT age, DXR_UINT observations)
{
    if (observations & 2u) return 0u;
    if (observations & 1u) return age < 8u ? age + 1u : 8u;
    return age ? age - 1u : 0u;
}

// Thin only low-energy proposals. The surviving estimate is divided by
// this probability, independently of the conditional directional MIS PDF.
DXR_SHARED float GuideSurvival(float importance, float pressure)
{
    if (!(pressure > 0.0f) || importance >= 0.08f) return 1.0f;
    float p = importance > 0.0f ? importance * 12.5f : 0.0f;
    return 1.0f - (pressure < 1.0f ? pressure : 1.0f) * 0.75f * (1.0f - p);
}

#undef DXR_UINT
#undef DXR_RGB
#undef DXR_SHARED
#ifdef __cplusplus
}
#endif
#endif
