static const uint FlagFog = 1u << 29;

// One previous triangle per ray type and column. Only a verified
// intersection can skip traversal, even if the brightest lamp changes.
bool FogShadow(float3 p, float3 dir, float limit, inout uint hint)
{
    if (disabledOptimizations & DisableFogBlockers) return TraceShadowAny(p,dir,limit);
    CountEvent(42);
    bool building;
    if (OccludesSegment(hint,p,dir,limit,ShadowRayMin,building))
    {
        CountEvent(43);
        return true;
    }
    return QueryBlocker(p,dir,limit,building,hint);
}

LightIterator BeginFogLights(float3 p, out uint fogSlice)
{
    LightIterator it = LocateLights(p);
    // The async volume starts before BuildLightGrid. Only read immutable
    // constants here. Dense tree nodes retain their original visit order.
    fogSlice = 9u;
#ifndef DXR_DIRECT_TRACE
    if (!(disabledOptimizations & DisableFogLights) && it.inGrid && !it.tree)
    {
        uint cell = it.cellBase >> 1u;
        uint packed = fogWordMasks[cell >> 4u][(cell >> 2u) & 3u];
        it.pendingWords = UnpackLightWords(packed,cell);
        int slab = int(floor((p.z - eyePosition.z + 48.0) / 12.0));
        fogSlice = slab >= 0 && slab < 8 ? uint(slab) : 8u;
        // The high byte is the union of occupied slabs for this XY cell.
        // Outside the slab range keep the unbounded ninth height mask.
        if (fogSlice < 8u)
        {
            uint slabs = windowMasks[cell >> 2u][cell & 3u] >> 24u;
            if (!(slabs & (1u << fogSlice))) it.pendingWords = 0u;
        }
        return it;
    }
#endif
    return CoarseLights(it);
}

float FogApertureAttenuation(LocalLight lamp, float3 delta)
{
    float d2 = dot(delta,delta);
    float distanceSq = d2 * lamp.inverseRadius * lamp.inverseRadius;
    float range = 1.0 - distanceSq;
    if (d2 < 0.01 || !InApertureRange(lamp.flags,range,(passOptions.w & QuarticLights) != 0u)) return 0.0;
    // No receiver normal in air. Only a projector needs the unit direction.
    float power = RangeAttenuation(lamp,range);
    if (lamp.flags & LightFlagSpot) power *= SpotAttenuation(lamp,delta * rsqrt(d2));
    if (lamp.flags >> 22u)
    {
        float radius = float((lamp.flags >> 13u) & 511u) / 256.0;
        float gain = float(lamp.flags >> 22u) / 32.0;
        float weight = saturate(1.0 - distanceSq / max(radius*radius,1e-6));
        power *= 1.0 + gain * weight * weight;
    }
    return power;
}

// Primary volume only. Reflected segments have arbitrary origins and
// cannot use the radial bounds. Tree leaves enumerate original light IDs
// individually, while sparse cells intersect whole words in NextLight.
bool NextFogLight(inout LightIterator it, out uint index, float threshold, uint slab, uint stepIndex)
{
    const uint depth = (disabledOptimizations & DisableFogLights) ? 0u : stepIndex;
    [loop] while (NextLight(it,index,threshold,slab,false,depth))
    {
        if (!depth || !it.tree) return true;
        if (fogDepthMasks[2u*(depth-1u)+(index >> 7u)][(index >> 5u)&3u] & (1u << (index&31u))) return true;
    }
    return false;
}

float3 FogLamp(float3 p, inout uint hint, bool volume, uint stepIndex = 0u)
{
    if (!fogHasLamp) return 0.0;
    uint fogSlice;
    LightIterator it = BeginFogLights(p,fogSlice);
    float strongest = 0.0;
    float3 direct = 0.0, target = p;
    uint i;
    [loop]
    while (NextFogLight(it,i,strongest,fogSlice,stepIndex))
    {
        const LocalLight light = lights[i];
        if (light.flags & LightFlagFill) continue;
        const float3 c = light.color * FogApertureAttenuation(light,light.position-p);
        if (RadiancePeak(c) > strongest)
        {
            strongest = RadiancePeak(c);
            target = light.position;
            direct = c;
        }
    }
    if (RankedLampVisible(strongest))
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
    float d = length(p - historyEye);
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
    if (!(qualityFlags & DisableVolumeRefinements) && fogLightDensity > 0.0)
        lobe = lerp(lobe,FogPhase(cosine,0.72),0.18);
    float phase = 0.11 + 0.095 * lobe;
    if (!(qualityFlags & DisableFogScatter))
        phase += min(0.05, 0.95 * max(0.0,eyePosition.w+fogLightDensity)) * FogPhase(cosine,0.56*0.56);
    return phase;
}

float FogLocalPhase(float3 view, uint packed)
{
    if (!packed) return 1.0;
    float2 oct = float2(packed & 255u, packed >> 8u) * (2.0 / 255.0) - 1.0;
    float cosine = dot(view,UnpackOctNormal(oct));
    float lobe = FogPhase(cosine,0.32);
    if (!(qualityFlags & DisableVolumeRefinements) && fogLightDensity > 0.0)
        lobe = lerp(lobe,FogPhase(cosine,0.57),0.25);
    return 0.55 + 0.45 * lobe;
}

// The mapping rejects removed lights and abrupt colour changes even
// when the replacement happens to have exactly the same peak intensity.
bool ReusableFogIncident(uint metadata, out uint id)
{
    id = FogSampleCount(metadata) ? CurrentLightIndex(metadata & 255u) : 0xffffffffu;
    return CanReuseFogIncident(metadata,id,lightCount);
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
    const float4 weights = TetrahedralWeights(frac(coord),stride);
    uint base = FogAddress(a.xy,a.z);
    uint4 taps = base + uint4(0u,stride.x,stride.x+stride.y,stride.x+stride.y+stride.z);
    [unroll]
    for (uint j = 0u; j < 4u; ++j)
    {
        if (weights[j] == 0.0) continue;
        uint4 old = oldFogCells[taps[j]];
        uint unused;
        if (!ReusableFogIncident(old.z,unused)) return false;
        float4 value = FogIncident(old);
        if (any(value.rgb > 0.0)) value.rgb *= FogLocalPhase(view,old.w >> 16u);
        incident += value * weights[j];
    }
    return true;
}

bool HasAperturePair(LocalLight lamp)
{
    return PairedSpot(lamp.flags,lamp.halfSpacing,dot(lamp.direction.xy,lamp.direction.xy));
}

float3 ApertureOffset(LocalLight lamp)
{
    const float2 right = float2(-lamp.direction.y,lamp.direction.x);
    return float3(right * (lamp.halfSpacing * rsqrt(max(dot(right,right),1e-6))),0.0);
}

struct FogApertures
{
    float3 delta, other;
    bool split;
};

FogApertures LocateFogApertures(LocalLight lamp, float3 p)
{
    FogApertures pair = (FogApertures)0;
    pair.delta = lamp.position - p;
    // A native vehicle projection can stand for both headlamps. Resolve
    // the nearer aperture before the cone test and visibility query.
    if (HasAperturePair(lamp))
    {
        const float3 right = ApertureOffset(lamp);
        pair.delta += dot(pair.delta,right) > 0.0 ? -right : right;
        pair.split = !(qualityFlags & DisablePairedSpotlights) && budgetPressure < 0.6;
        if (pair.split) pair.other = 2.0*(lamp.position-p)-pair.delta;
    }
    return pair;
}

FogApertureWeights EvaluateFogApertures(LocalLight lamp, FogApertures pair)
{
    float first = FogApertureAttenuation(lamp,pair.delta);
    float second = 0.0;
    [branch] if (pair.split) second = FogApertureAttenuation(lamp,pair.other);
    return FogWeights(first,second,pair.split);
}

float3 FogLampPower(float3 color, FogApertureWeights apertures)
{
    return color * apertures.first + color * apertures.second;
}

void MergeFogLight(inout FogReservoir r, uint2 old, uint id, float3 p, float fresh, inout uint seed)
{
    if (id >= lightCount) return;
    uint count = min(FogSampleCount(old.x),4u);
    LocalLight lamp = lights[id];
    if (uint(lamp.pad.y) != (old.x >> 16u) || (lamp.flags & (LightFlagEmergency | LightFlagFill))) return;
    // Both history taps are evaluated at p. The selected lamp already
    // passed the same cone, range and split-aperture tests here.
    FogApertureWeights apertures = r.apertures;
    [branch] if (id != r.id)
        apertures = EvaluateFogApertures(lamp,LocateFogApertures(lamp,p));
    float power = RadiancePeak(FogLampPower(lamp.color,apertures));
    // Apply the fresh cutoff at the destination before a previous cell's
    // normalization can amplify a lamp outside the current proposal set.
    if (!RankedLampVisible(power)) return;
    float weight = power * f16tof32(old.y);
    if (weight <= 0.0 || !isfinite(weight)) return;
    CountEvent(49);
    r = OfferFogLight(r,id,apertures,min(weight,2.0*fresh)*float(count),Random(seed));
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
float3 SampleFogLights(float3 p, uint stepIndex, inout uint seed, inout uint hint,
    out uint2 meta, out uint4 history, out bool hasHistory, out float3 scattered)
{
    scattered = 0.0;
    meta = 0u;
    history = 0u;
    hasHistory = false;
    if (!fogHasLamp) return 0.0;
    uint slice;
    LightIterator it = BeginFogLights(p,slice);
    FogReservoir r = (FogReservoir)0;
    float3 flash = 0.0, flashDelta = 0.0;
    uint i;
    [loop]
    while (NextFogLight(it,i,0.0,slice,stepIndex))
    {
        LocalLight lamp = lights[i];
        if (lamp.flags & LightFlagFill) continue;
        FogApertures pair = LocateFogApertures(lamp,p);
        FogApertureWeights apertures = EvaluateFogApertures(lamp,pair);
        float3 c = FogLampPower(lamp.color,apertures);
        float power = RadiancePeak(c);
        if (!RankedLampVisible(power)) continue;
        if (lamp.flags & LightFlagEmergency)
        {
            if (power > RadiancePeak(flash)) { flash = c; flashDelta = pair.delta; }
        }
        else r = OfferFogLight(r,i,apertures,power,Random(seed));
    }
    float3 result = 0.0;
    if (r.sum > 0.0)
    {
        CountEvent(48);
        r.samples = 1u;
        float fresh = r.sum;
        uint3 previous;
        if (ReadFogHistory(p,previous,history))
        {
            // A flash invalidates the combined radiance, but we can still
            // retest a regular lamp in the same cell at the new point.
            uint id;
            hasHistory = ReusableFogIncident(history.z,id);
            MergeFogLight(r,history.zw,id,p,fresh,seed);
            int2 cell = int2(previous.xy);
            int2 stepXY = (seed & 1u) ? int2(1,0) : int2(0,1);
            int2 tap = cell + ((seed & 2u) ? stepXY : -stepXY);
            if (all(tap >= 0) && all(tap < int2(160,90)))
            {
                uint neighbour = FogAddress(uint2(tap),previous.z);
                uint4 adjacent = oldFogCells[neighbour];
                uint adjacentId;
                bool live = ReusableFogIncident(adjacent.z,adjacentId);
                MergeFogLight(r,adjacent.zw,adjacentId,p,fresh,seed);
                // Reuse the spatial reservoir tap for one additional transport
                // step. The previous incident field includes earlier orders.
                if (!(qualityFlags & DisableFogScatter) && hasHistory && live)
                {
                    float density = max(0.0,eyePosition.w + fogLightDensity);
                    float gain = min(0.19, density * 5.0);
                    scattered = gain * LimitRadiance(FogIncident(adjacent).rgb, min(2.0,2.0*fresh));
                }
            }
        }
        LocalLight lamp = lights[r.id];
        // The reservoir keeps both cone evaluations at this point. Only
        // the aperture positions are needed again for visibility.
        FogApertures pair = LocateFogApertures(lamp,p);
        float3 c = FogLampPower(lamp.color,r.apertures);
        float w = min(65504.0,r.sum / (float(r.samples) * max(1e-6,RadiancePeak(c))));
        float3 direction = pair.delta;
        if (pair.split)
        {
            // Visibility belongs to each aperture. The reservoir still
            // proposes the pair once, with its combined unoccluded power.
            float3 a = lamp.color * r.apertures.first;
            float3 b = lamp.color * r.apertures.second;
            if (any(a > 0.0) && !FogLampVisible(p,pair.delta,hint)) a = 0.0;
            uint secondHint = hint;
            if (any(b > 0.0) && !FogLampVisible(p,pair.other,secondHint)) b = 0.0;
            if (!(qualityFlags & DisableVolumeRefinements))
            {
                // Both the camera and reflected volume must see the direction
                // of the surviving headlamp when a post hides its partner.
                float3 source = pair.delta * RadiancePeak(a) + pair.other * RadiancePeak(b);
                // Each aperture now includes its half weight before squaring.
                if (dot(source,source) > 2.5e-9) direction = source;
            }
            result = LimitRadiance((a+b)*w,8.0);
        }
        else if (FogLampVisible(p,pair.delta,hint)) result = LimitRadiance(c*w,8.0);
        uint2 oct = uint2(round(saturate(PackOctNormal(direction)*0.5+0.5)*255.0));
        meta.x = r.id | (r.samples << 8u) | (uint(lamp.pad.y) << 16u);
        meta.y = f32tof16(w) | (oct.x << 16u) | (oct.y << 24u);
    }
    if (any(flash > 0.0))
    {
        meta.x |= FogFlashBit;
        uint flashHint = 0u;
        if (FogLampVisible(p,flashDelta,flashHint)) result += flash;
    }
    return result;
}

// Choose a nearby sign by projected area. The guided ray resolves its
// animated texture, colour and occlusion, including cutouts in front of it.
float3 FogSign(float3 p, inout uint seed)
{
    if (!(flags & FlagEmissive) || !(flags & FlagHasEmissive)) return 0.0;
    uint4 ids = EmitterProposals(p.xy);
    if (!any(ids)) return 0.0;
    float best = 0.0, solidAngle = 0.0;
    float3 delta = 0.0;
    [unroll]
    for (uint j = 0u; j < 4u; ++j)
    {
        if (!ids[j]) continue;
        NeeTriangle tri = neeTriangles[max(1u,ids[j])-1u];
        float3 d = EmitterOffset(tri,p);
        float d2 = dot(d,d);
        if (d2 < 0.04 || d2 > EmitterReach * EmitterReach) continue;
        float projected = ProjectedEmitterArea(tri,d,rsqrt(d2));
        float angle = projected / (d2 + tri.area);
        if (angle * tri.gain > best)
        {
            best = angle * tri.gain;
            delta = d;
            solidAngle = angle;
        }
    }
    if (best < 0.01) return 0.0;
    float survival;
    if (!KeepGuide(best,seed,survival)) return 0.0;
    CountEvent(71);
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
    return emitted * (solidAngle / (3.141593 * survival));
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
            if (visibility > 0.0) sun = sunlight * (visibility * FogSunTransmission(p));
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

// Air on a finite foreground layer over an already integrated sky.
// A purely additive layer needs extinction but no new scattering query.
float4 ReflectedLayerAir(RayDesc ray, float reach, float transmission, bool openSky)
{
    const float scatter = SkyLayerScatter(transmission,openSky);
    float4 air = ReflectedAir(ray,reach,scatter == 0.0);
    air.rgb *= scatter;
    return air;
}
