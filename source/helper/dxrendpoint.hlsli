// Local movement can invalidate a diffuse endpoint without throwing
// away all the lighting in a 24 m cell. Keep a distinct cache domain.
uint DiffuseRevision(float3 at, out bool changing)
{
    changing = false;
    // The confidence experiment keeps the local grid at every PT level.
    bool finePt = parity == 22u && (CameraLoad() > 0u || CameraExperiment(ConfidenceCache));
    if (!(hybridInfo.x & HybridGI) && !finePt) return ScreenSlot(at,0u);
    int2 xy = int2(floor((at.xy-gridOrigin.xy)/6.0));
    if (any(xy < 0) || any(xy >= 64)) return ScreenSlot(at,0u);
    uint index = uint(xy.y*64+xy.x);
    uint revision = irradianceCells[index>>2u][index&3u];
    changing = CameraExperiment(ConfidenceCache) && revision == 0u;
    return cacheEpoch ^ revision ^ (finePt ? 0x0738f513u : 0xf81e2d03u);
}

// Full lighting key plus a secondary tag for position and normal collisions.
uint CellTag(int3 cell, uint normalTag)
{
    return normalTag | (uint(cell.x & 127) << 9u) | (uint(cell.y & 127) << 16u) |
        (uint(cell.z & 127) << 23u) | 0x80000000u;
}

bool ReadIrradiance(uint key, uint tag, out float3 value, out uint age, out uint score, out uint slot)
{
    // All placement decisions read the completed bank. Never inspect a
    // concurrent writer's payload after claiming a slot in the other bank.
    uint bank = ((frame^1u)&1u)*WorldSlots;
    slot = key & (WorldSlots-1u);
    uint4 old = worldBounce[bank+slot];
    uint check = Hash(tag)&0x1fff0000u;
    bool matchTag = (old.z&0x1fff0000u)==check;
    age = IrradianceAge(frame-old.w,old.z>>29u);
    bool match = old.x==key && matchTag;
    [branch] if (CameraExperiment(PairedIrradiance) && (!match || age>1u))
    {
        SamplingEvent(WorldSecondProbe);
        uint other = AlternateSlot(key,tag,WorldSlots-1u);
        uint4 alt = worldBounce[bank+other];
        uint altAge = IrradianceAge(frame-alt.w,alt.z>>29u);
        bool altTag = (alt.z&0x1fff0000u)==check;
        bool altMatch = alt.x==key && altTag;
        if (ChooseAlternate(match,age,altMatch,altAge))
        {
            slot = other;
            if (altMatch && altAge<8u)
            {
                if (old.x==key && !matchTag) SamplingEvent(WorldSecondTag);
                old = alt;
                age = altAge;
                matchTag = true;
                SamplingEvent(WorldSecondHit);
            }
        }
    }
    score = IrradianceScore(old.y,old.z);
    value = float3(UnpackHalf2(old.y & 0x7fff7fffu),f16tof32(old.z & 0x7fffu));
    bool recent = age<8u;
    bool finiteValue = all(isfinite(value));
    if (hybridInfo.x & HybridCensus)
    {
        FrameEvent(80u);
        if (recent && old.x==key && matchTag && finiteValue && frame-old.w>1u) SamplingEvent(WorldSparseHit);
        if (old.x != key)
        {
            FrameEvent(81u);
            if (!any(old.xyz)) SamplingEvent(WorldEmpty);
            else if (!recent) SamplingEvent(WorldStale);
            else SamplingEvent(WorldOtherKey);
        }
        else if (!matchTag) FrameEvent(82u);
        else if (!recent) FrameEvent(83u);
        else if (!finiteValue) FrameEvent(84u);
    }
    return recent && old.x == key && matchTag && finiteValue;
}

// Only exact cell refreshes may use an unconfirmed estimate. Gate
// neighbouring taps and PT termination on at least two observations.
bool LoadIrradiance(uint key, uint tag, out float3 value, out uint age)
{
    uint score, unusedSlot;
    if (!ReadIrradiance(key,tag,value,age,score,unusedSlot)) return false;
    if (CameraExperiment(ConfidenceCache) && score < 2u)
    {
        SamplingEvent(WorldUncertain);
        return false;
    }
    return true;
}

// Bridge an empty cell only between two recent samples on the same
// nearly planar receiver. Never promote the interpolated result, so a
// missed cell cannot propagate stale light beyond its two neighbours.
bool BracketAxis(int3 cell, uint lightingKey, uint normalTag, float3 n, bool front,
    float3 delta, uint axis, out float3 value)
{
    value = 0.0;
    if (abs(n[axis]) > 0.1) return false;
    int3 stepCell = 0;
    stepCell[axis] = 1;
    int3 a = cell-stepCell, b = cell+stepCell;
    float3 lo, hi;
    uint ageA, ageB;
    [branch] if (!LoadIrradiance(RadianceKey(a,lightingKey,n,front),CellTag(a,normalTag),lo,ageA) || ageA > 2u)
        return false;
    if (!LoadIrradiance(RadianceKey(b,lightingKey,n,front),CellTag(b,normalTag),hi,ageB) || ageB > 2u)
        return false;
    if (any(abs(lo-hi) > 0.025+0.2*min(lo,hi))) return false;
    value = lerp(lo,hi,0.5+0.5*delta[axis]);
    return true;
}

bool BracketIrradiance(int3 cell, uint lightingKey, uint normalTag, float3 n, bool front,
    float3 delta, out float3 value)
{
    float3 slope = abs(n);
    uint axis = slope.x < slope.y ? 0u : 1u;
    if (slope.z < slope[axis]) axis = 2u;
    if (BracketAxis(cell,lightingKey,normalTag,n,front,delta,axis,value)) return true;
    // A horizontal floor or vertical wall offers another tangent pair.
    // Avoid the second pair on low-load or strongly tilted surfaces.
    if (CameraLoad() < 4u) return false;
    uint a = (axis+1u)%3u, b = (axis+2u)%3u;
    axis = slope[a] < slope[b] ? a : b;
    if (!BracketAxis(cell,lightingKey,normalTag,n,front,delta,axis,value)) return false;
    SamplingEvent(SpatialIrradiance);
    return true;
}

// Keep ray-range heuristics separate from the global effects budget.
float DiffusePressure()
{
    return float(CameraLoad()) * 0.125;
}

// Trace one weighted local shadow for a matte endpoint. A bright occluded
// light must not make all other sources implicitly visible.
float3 MatteEndpoint(HitInfo h, float3 at, float3 weight, float3 sky, bool directOnly, bool sampleGuide)
{
    float3 n = h.worldNormal;
    float bias = OriginBias(at,h.t);
    float3 lift = RayFace(h)*bias;
    float3 origin = at+lift;
    float3 ambient = ambientColor*ambientScale*lerp(1.0,0.85,saturate(0.5-0.5*n.z));
    float3 irradiance = directOnly ? 0.0 : ambient;
    float nl = saturate(dot(n,sunDirection));
    float3 selected = 0.0, source = 0.0;
    uint selectedId = lightCount;
    float totalPower = 0.0;
    float fillSum = 0.0;
    uint fillId = lightCount;
    uint rng = Hash(frame ^ asuint(at.x) ^ Hash(asuint(at.y) ^ asuint(at.z)));
    LightIterator it = BeginSurfaceLights(at);
    bool sampled = (hybridInfo.y & SampleSecondary) != 0u;
    if (sampled) SamplingEvent(1u);
    LightDraws draws = BeginDraws(it,n,sampled,false,rng);
    uint id;
    float correction;
    [loop] while (NextDraw(it,draws,id,correction,n))
    {
        ProfileEvent(45u);
        LightSample(id,1u);
        LocalLight l = lights[id];
        float3 delta = l.position-at;
        float d2 = dot(delta,delta);
        float falloff = 1.0-d2*l.inverseRadius*l.inverseRadius;
        if (d2 <= 0.04 || falloff <= 0.0) continue;
        LightSample(id,2u);
        float3 dir = delta*rsqrt(d2);
        bool sharedFill = sampled && (l.flags & LightFlagFill) && (l.flags & LightFlagOccludeFill);
        if (!sharedFill && (l.flags & LightFlagFill))
        {
            // Only a diffuse Hybrid endpoint can use this estimator.
            // Keep the primary surface, explicit emitters, moving and
            // mapped lights exact. Sample one remaining shadow by power.
            if ((hybridInfo.x & HybridGI) && (l.flags & LightFlagOccludeFill) &&
                !(l.flags & (LightFlagVehicle | LightFlagEmergency | LightFlagWindow | LightFlagFixedSource)) &&
                !LampBinding(id))
            {
                float power = RadiancePeak(l.color)*FillPower(l,falloff,dot(n,dir));
                if (power > 0.0)
                {
                    LightSample(id,3u);
                    ProfileEvent(48u);
                    fillSum += power;
                    const float draw = Random(rng)*fillSum;
                    if (fillId == lightCount || draw < power) fillId = id;
                }
            }
            else irradiance += l.color * VisibleFill(id,l,falloff,dot(n,dir),at,n,false);
            continue;
        }
        float3 value = l.color*(sharedFill ? FillPower(l,falloff,dot(n,dir)) :
            DirectAttenuation(l,n,dir,RangeAttenuation(l,falloff)));
        float power = RadiancePeak(value);
        if (power <= 0.0) continue;
        LightSample(id,3u);
        totalPower += power*correction;
        if (Random(rng)*totalPower < power*correction)
        {
            selected = value/power;
            source = delta;
            selectedId = id;
        }
    }
    if (sampled && selectedId < lightCount)
    {
        LocalLight l = lights[selectedId];
        if (l.flags & LightFlagFill)
        {
            float d2 = dot(source,source);
            float lit = VisibleFill(selectedId,l,1.0-d2*l.inverseRadius*l.inverseRadius,
                dot(n,source*rsqrt(d2)),at,n,false);
            float estimate = FillPower(l,1.0-d2*l.inverseRadius*l.inverseRadius,dot(n,source*rsqrt(d2)));
            if (estimate > 0.0) irradiance += selected*(totalPower*lit/estimate);
            totalPower = 0.0;
        }
    }
    if (fillId < lightCount)
    {
        ProfileEvent(49u);
        LocalLight fillLight = lights[fillId];
        if (!OccludedFill(fillLight,at,n,false,fillId))
        {
            LightSample(fillId,7u);
            irradiance += fillLight.color*(fillSum/max(1e-8,RadiancePeak(fillLight.color)));
        }
        else LightSample(fillId,6u);
    }
    // Share the visibility and pane traversal code for both light types.
    [loop] for (uint kind=0u; kind<2u; ++kind)
    {
        if (kind ? totalPower <= 0.0 : nl*sunIntensity <= 0.0) continue;
        float3 delta = source-lift;
        float reach = length(delta);
        float3 dir = kind ? delta/max(reach,1e-5) : sunDirection;
        float limit = kind ? ShadowReach(reach,0.35) : min(maxRayDistance,120.0);
        float visibility;
        if (kind) visibility = HybridLamp(selectedId,origin,RayFace(h));
        else visibility = HybridSun(origin,RayFace(h),limit);
        if (visibility < 0.0)
        {
            if (SecondaryShadow(origin,dir,limit,kind,false,bias*0.5,kind ? selectedId : 256u,kind ? 98u : 96u))
            {
                if (kind) LightSample(selectedId,6u);
                continue;
            }
            visibility = 1.0;
        }
        else if (kind) LightSample(selectedId,4u);
        else SamplingEvent(SunServed);
        if (visibility <= 0.0) { if (kind) LightSample(selectedId,6u); continue; }
        float3 incoming = visibility*(kind ? selected*totalPower : sunColor*sunIntensity*nl*CloudShadowAt(at));
        if (kind || !(qualityFlags & 2u))
            incoming *= LightTransmission(origin,dir,bias*0.5,kind ? limit : min(8.0,limit));
        if (kind && any(incoming>0.0)) LightSample(selectedId,7u);
        irradiance += incoming*TerminatorWeight(h,dir);
    }
    if (!directOnly && probeHistory && !(qualityFlags & 1u) && h.t < 36.0)
    {
        float3 bounce = CachedBounce(at,n,true);
        // Replace some of the uniform terminal ambient with local irradiance.
        // A missing or occluded probe leaves the analytic estimate intact.
        if ((hybridInfo.x & HybridGI) && RadiancePeak(bounce) > 0.0)
        {
            irradiance += 0.5*(min(bounce,2.0*ambient)-ambient);
        }
        irradiance += ProbeBounceWeight*(1.0-h.metallic)*bounce;
    }
    float3 result = weight*irradiance+sky;
    // A guide in the same grid cell need not illuminate this receiver.
    // Preserve the actual textured emitter and pane visibility without
    // running the glossy material and primary light ranking a second time.
    [branch] if (sampleGuide)
    {
        float unused, scale;
        float4 guide;
        // Match RebuiltLight and the diffuse weight removed by the cache writer.
        result += weight * SampleEmitter(origin,n,0.0,rng,unused,false,0.0,scale,guide,EmitterReach);
    }
    return result;
}

// Retain the original key on fine levels. Larger cells additionally
// separate geometric faces, planes and triangles, even inside one mesh.
uint EndpointSlot(HitInfo h, float3 at, uint level, uint revision)
{
    uint surface = h.slot ^ (h.diffuseSlot*0x85ebca6bu) ^ h.family ^ Hash(h.meshKey);
    if (level>=4u)
    {
        uint plane = asuint(int(round(dot(RayFace(h),at)*32.0)));
        surface ^= Hash(h.triangleKey ^ Hash(h.faceOct) ^ Hash(plane));
    }
    return revision ^ Hash(surface ^ (level*0xc2b2ae35u));
}

bool ParentIrradiance(HitInfo h, float3 at, float size, uint level, uint revision, uint normalTag, bool more, out float3 value)
{
    SamplingEvent(WorldParentTest);
    int3 cell = int3(floor(at/(2.0*size)));
    uint lightingKey = EndpointSlot(h,at,level+1u,revision) ^ (more ? 0x9e3779b9u : 0u);
    uint key = RadianceKey(cell,lightingKey,h.worldNormal,h.frontFace);
    uint age, score, unusedSlot;
    if (!ReadIrradiance(key,CellTag(cell,normalTag),value,age,score,unusedSlot)) return false;
    return ParentTrusted(age,score);
}

#include "dxrnetwork.hlsli"

float3 RasterEndpointLight(HitInfo h, float3 at, float3 view, bool glossy, bool more, bool fastDiffuse,
    float coneWidth, uint segment, bool allowTermination, out bool terminated, out float measuredLuma)
{
    terminated = false;
    measuredLuma = -1.0;
    float3 light;
    if (ShadeTicker(h,at,view,light)) return light;
    float3 f0 = lerp(h.specular.xxx,saturate(h.albedo),h.metallic);
    float3 weight = h.albedo*(1.0-f0)*(1.0-h.metallic);
    // A diffuse ray arriving on ordinary dry concrete or plaster does
    // not need a glossy evaluation. Leave primary and glossy hits intact.
    bool ordinary = !more && !glossy && OrdinaryDiffuseReceiver(h);
    bool eligible = (giMode & RasterWorldCache) && !(hybridInfo.y & SkipDiffuseCache) && !glossy && (ordinary || SurfaceIsStaticMatte(h)) &&
        !h.vehicleOwner && !h.coatCode && !h.flakes && !h.customPbr && !(h.family & (1u|2048u|16384u)) &&
        dot(h.worldNormal,view) >= 0.25 && all(weight >= (ordinary ? 0.016 : 0.04));
    // Anchor each resolution in world space. A short ray crossing a
    // corner must not inherit illumination from the opposite wall.
    uint level = coneWidth < 0.25 ? 0u : (coneWidth < 0.5 ? 1u : (coneWidth < 1.0 ? 2u : 3u));
    // Broad diffuse continuations need only direct illumination. Their
    // next segment supplies the environment and indirect contribution.
    bool distantMatte = more && coneWidth >= 0.5 && h.t >= 12.0 && !h.vehicleOwner &&
        !h.coatCode && !h.flakes && h.roughness >= 0.6 && !h.metallic;
    bool matte = fastDiffuse && (!more || distantMatte) && !glossy && (ordinary || SurfaceIsStaticMatte(h)) &&
        !(h.family & (2048u|1u|512u)) && !h.customPbr && !areaCount;
    // Broaden the matte path for dry diffuse receivers. A continuation
    // supplies indirect light. Terminal hits retain guided emission.
    bool broad = fastDiffuse && !glossy && BroadDielectric(h) && !areaCount &&
        h.staticBuilding && !(h.family & 512u) && h.metallic<=0.01 && h.specular<=0.05 &&
        dot(h.worldNormal,view)>0.4 && coneWidth>=0.25;
    if (broad && segment == 1u && parity == 22u && (giMode & RasterIndependent)) matte = true;
    // Only cache direct illumination for a continuing diffuse path. This
    // expands reuse on dry masonry without caching view-dependent lobes.
    if (more && broad && CameraLoad() >= 4u && coneWidth >= 0.5) matte = true;
    bool distant = CameraExperiment(CoarseIrradiance) && eligible && level == 3u && broad && matte &&
        h.faceOct != 0u && h.t>=12.0 && dot(RayFace(h),h.worldNormal)>0.995;
    if (distant) level = DistantLevel(coneWidth,h.t);
    bool coarse = level>=4u;
    float size = float(1u << level)*0.125;
    // A view-dependent full BRDF cannot be promoted as irradiance.
    // Keep the terminal lookup for early termination of a continuation.
    bool canTerminate = !coarse && more && allowTermination && (giMode & RasterHistoryValid) && coneWidth >= size;
    eligible = eligible && (matte || canTerminate);
    bool footprintOk = coneWidth >= size*0.5 && h.t > size*1.733;
    if (!glossy && (giMode & RasterWorldCache))
    {
        if (!eligible) ProfileEvent(20u);
        else if (!footprintOk) ProfileEvent(21u);
        else ProfileEvent(22u);
    }
    eligible = eligible && footprintOk;
    uint revision = 0u;
    [branch] if (eligible)
    {
        bool changing;
        revision = DiffuseRevision(at,changing);
        // Keep the full fresh estimator. Bypass table probes, early exits,
        // spatial reads and write contention until the region settles.
        if (changing)
        {
            SamplingEvent(WorldTransient);
            eligible = false;
        }
    }
    // Cache misses and uncached hits share one copy of both lighting paths.
    // Keep the lookup and all writes restricted to eligible receivers.
    int3 cell = 0;
    uint age = 0u, score = 0u, writeSlot = 0u;
    bool neural = CameraStudyEnabled(StudyNeural);
    bool useAgreement = coarse || CameraExperiment(ConfidenceCache);
    uint normalTag = 0u, tag = 0u, lightingKey = 0u, key = 0u;
    float3 sky = 0.0, irr = 0.0;
    if (!more && (eligible || matte)) sky = SurfaceSkySpecular(h.worldNormal,view,h.roughness,f0);
    bool valid = false;
    // Only stable diffuse receivers may retain illumination up to three frames
    // longer. Geometry, light and caster changes still invalidate the key.
    bool relaxed = ordinary && DiffusePressure() >= 0.5;
    bool stable = relaxed && (hybridInfo.x & HybridDiffuseRate) && h.roughness >= 0.65 && coneWidth >= 0.5;
    uint ageLimit = stable ? 7u : (relaxed ? 6u : 4u);
    bool refresh = true;
    [branch] if (eligible)
    {
        cell = int3(floor(at/size));
        uint2 oct = uint2(round(saturate(PackOctNormal(h.worldNormal)*0.5+0.5)*15.0));
        normalTag = oct.x | (oct.y<<4u) | (h.frontFace ? 256u : 0u);
        tag = CellTag(cell,normalTag);
        // Continuations have direct illumination only. Feeding a terminal
        // estimate into one would count the indirect contribution twice.
        lightingKey = EndpointSlot(h,at,level,revision);
        if (level == 4u) SamplingEvent(WorldTwoMetres);
        if (level == 5u) SamplingEvent(WorldFourMetres);
        // Only a recent full endpoint can replace a continuation. Keep
        // the scheduled refresh on the traced path and the two caches disjoint.
        if (canTerminate && !neural)
        {
            uint fullKey = RadianceKey(cell,lightingKey,h.worldNormal,h.frontFace);
            bool reuseFull = false;
            if (((fullKey+frame)&3u) != 0u)
            {
                reuseFull = LoadIrradiance(fullKey,tag,irr,age) && age <= 2u;
                // Two agreeing terminal samples may also replace a path.
                // Keep the 1-in-4 refresh and never promote spatial estimates.
                [branch] if (!reuseFull && CameraLoad() >= 5u && broad &&
                    !(hybridInfo.y & SkipWorldInterpolation))
                    reuseFull = BracketIrradiance(cell,lightingKey,normalTag,h.worldNormal,h.frontFace,
                        frac(at/size)-0.5,irr);
            }
            if (reuseFull)
            {
                terminated = true;
                ProfileEvent(23u);
                FrameEvent(0u);
                return irr*weight + SurfaceSkySpecular(h.worldNormal,view,h.roughness,f0);
            }
        }
        eligible = matte;
    }
    [branch] if (eligible && neural)
    {
        key = RadianceKey(cell,lightingKey ^ (more ? 0x9e3779b9u : 0u),h.worldNormal,h.frontFace);
        if (NetworkPredict(key,tag,frac(at/size),irr)) return irr*weight+sky;
    }
    [branch] if (eligible && !neural)
    {
        if (more) lightingKey ^= 0x9e3779b9u;
        key = RadianceKey(cell,lightingKey,h.worldNormal,h.frontFace);
        if (giMode & RasterHistoryValid) valid = ReadIrradiance(key,tag,irr,age,score,writeSlot);
        else
        {
            writeSlot = key & (WorldSlots-1u);
            ProfileEvent(24u);
        }
        [branch] if (!valid && !(hybridInfo.y & SkipWorldInterpolation) && (giMode & RasterHistoryValid) && ((key+frame)&3u) != 0u && coneWidth >= size)
        {
            float3 interpolated;
            // Read a naturally populated parent only near a scale transition.
            // Never promote it, replace a continuation or suppress the refresh phase.
            [branch] if (distant && level < 5u && (level == 3u || h.t>=14.0))
            {
                if (ParentIrradiance(h,at,size,level,revision,normalTag,more,interpolated))
                {
                    FrameEvent(0u);
                    SamplingEvent(WorldParentHit);
                    return interpolated*weight+sky;
                }
            }
            if (!coarse && BracketIrradiance(cell,lightingKey,normalTag,h.worldNormal,h.frontFace,frac(at/size)-0.5,interpolated))
            {
                FrameEvent(0u);
                ProfileEvent(25u);
                return interpolated*weight+sky;
            }
        }
        if (valid && useAgreement)
        {
            ageLimit = RefreshInterval(score,ageLimit);
            if (coarse) ageLimit = score<2u ? 1u : min(3u,ageLimit);
            if (score >= 4u) SamplingEvent(WorldTrusted);
        }
        refresh = age >= ageLimit || (key+frame)%ageLimit == 0u;
        if (valid)
        {
            FrameEvent(0u);
            if (refresh)
            {
                ProfileEvent(26u);
                if (age >= ageLimit) ProfileEvent(86u);
                else ProfileEvent(85u);
            }
            else ProfileEvent(27u);
        }
        else if (giMode & RasterHistoryValid) ProfileEvent(28u);
    }
    float3 measured = irr;
    // The rotating refresh prevents promotion from freezing the EMA.
    [branch] if (!valid || refresh)
    {
        bool sampleGuide = matte && !more && HasEmitterGuide(at+RayFace(h)*OriginBias(at,h.t));
        if (sampleGuide && !(ordinary || HybridMatte(h)))
        {
            ProfileEvent(29u);
            matte = false;
        }
#ifdef DXR_SPLIT_SECOND
        if (matte) SamplingEvent(24u);
#endif
        if (matte) ProfileEvent(30u);
        else ProfileEvent(31u);
        [branch] if (matte) light = MatteEndpoint(h,at,weight,sky,more,sampleGuide);
        else
        {
            LightEvalOptions bounce = SurfaceLightOptions(glossy);
            bounce.directOnly = more;
            bounce.diffuseBounce = fastDiffuse;
            bounce.emitterWeight = more ? 0.0 : 1.0;
            light = RebuiltLight(h,at,view,bounce);
        }
        // A refresh can blend both history and neighbouring irradiance
        // into the return value. Measure the observation before either.
        if (segment == 0u && !glossy && TrackGiVariation() && all(isfinite(light)))
            measuredLuma = dot(max(light,0.0),float3(0.2126,0.7152,0.0722));
        if (!eligible || !matte) return light;
        if (!all(isfinite(light))) return 0.0;
        float3 fresh = clamp((light-sky)/weight,0.0,65504.0);
        [branch] if (neural)
        {
            NetworkLearn(key,tag,frac(at/size),fresh);
            return light;
        }
        float blend = age >= ageLimit ? 0.5 : 0.25;
        if (useAgreement)
        {
            score = valid ? UpdateAgreement(score,RadiancePeak(abs(irr-fresh)),
                max(RadiancePeak(irr),RadiancePeak(fresh))) : 1u;
            if (!score)
            {
                SamplingEvent(WorldChanged);
                blend = 1.0;
            }
        }
        else score = 0u;
        irr = valid ? lerp(irr,fresh,blend) : fresh;
        measured = irr;
        age = 0u;
        if (!coarse && (giMode & RasterHistoryValid) && !(hybridInfo.y & SkipWorldInterpolation))
        {
            float3 delta = frac(at/size)-0.5;
            float3 acc = irr;
            float total = 1.0;
            [unroll] for (uint axis=0;axis<3;++axis)
            {
                if (abs(h.worldNormal[axis]) > 0.25) continue;
                int3 other = cell;
                other[axis] += delta[axis] < 0.0 ? -1 : 1;
                float3 adjacent;
                uint adjacentAge;
                if (LoadIrradiance(RadianceKey(other,lightingKey,h.worldNormal,h.frontFace),
                    CellTag(other,normalTag),adjacent,adjacentAge))
                {
                    float w = abs(delta[axis])*(0.5-0.0625*float(adjacentAge));
                    acc += w*clamp(adjacent,irr*0.5,irr*1.5+0.02);
                    total += w;
                }
            }
            irr = acc/total;
        }
    }
    uint current = (frame&1u)*WorldSlots + writeSlot;
    uint prior;
    InterlockedExchange(worldBounce[current].w,frame,prior);
    if (prior == frame) ProfileEvent(57u);
    else ProfileEvent(87u);
    if (prior != frame)
    {
        if (writeSlot != (key & (WorldSlots-1u))) SamplingEvent(WorldSecondWrite);
        // Keep spatial filtering out of the next agreement measurement.
        float3 saved = useAgreement ? measured : irr;
        worldBounce[current].xyz = uint3(key,IrradianceRG(RasterHalf(saved.rg),score),
            (age<<29u)|(Hash(tag)&0x1fff0000u)|IrradianceB(f32tof16(saved.b),score));
    }
    return irr*weight+sky;
}
