// One fresh cosine sample plus reprojected temporal and spatial reservoirs.
// Each path stores a static secondary vertex. Its original projected solid
// angle converts the old proposal to the current receiver's cosine measure.
RWTexture2D<uint> giReservoirs : register(u24);
RWTexture2D<uint> oldGiReservoirs : register(u25);

// Packed tail rows follow all hit records, even on an odd raster. The
// active extent may shrink within a larger allocation. A resize seeds GI.
uint2 GlossyGiAddress(uint2 cell)
{
    return uint2(4u*cell.x + (cell.y & 3u),GlossyGiRow(renderSize.y,cell.y));
}

void ClearGlossyGi(uint2 cell)
{
    if (passOptions.w & SeparateGlossyGi) giReservoirs[GlossyGiAddress(cell)] = 0u;
}

void StoreGlossyGi(uint2 cell, float3 incident, LightingProjection prior)
{
    float3 value = incident;
    if (giMode == RasterGiReuse && prior.depth > 0.0 && prior.nearest.x > 0.94 &&
        !(qualityFlags & DisableGlossyTransfer) && budgetPressure < 0.6)
    {
        uint word = oldGiReservoirs[GlossyGiAddress(uint2(prior.cell))];
        // Retain a short, validated estimate through sparse hits. The
        // diffuse history has its own much longer response and clamp.
        const float trust = (1.0-prior.reactive) * smoothstep(0.94,0.995,prior.nearest.x);
        const float keep = trust * lerp(0.72,0.12,smoothstep(0.5,8.0,prior.speed));
        value = lerp(incident,UnpackCacheHdr10(word),keep);
    }
    giReservoirs[GlossyGiAddress(cell)] = RadiancePeak(value) > 0.0001 ? PackCacheHdr10(max(value,0.0)) : 0u;
}

struct GiPath
{
    float3 position;
    uint normalOct; // retain the exact 10+10 bits across reconnections
    float3 radiance;
    float geometry;
    uint age;
    uint tail;
};

float GiRadianceGain(float3 light, float gain, float limit)
{
    return GiLimitedGain(RadiancePeak(light),dot(light,float3(0.2126,0.7152,0.0722)),gain,limit);
}

float3 LimitGiRadiance(float3 light, float limit)
{
    return light * GiRadianceGain(light,1.0,limit);
}

float4 UnpackGiRadiance(uint rg, uint bw)
{
    return f16tof32(uint4(rg & 65535u, rg >> 16u, bw & 65535u, bw >> 16u));
}

// Direct emission is never in the reservoir. Drop the cached bounce
// only if it could itself exceed the local bound.
void RejectGiOutlier(uint2 cell, float limit)
{
    if (!StoresGiReservoirs(giMode) || limit >= MaxGiBouncePeak) return;
    const uint2 dest = cell * uint2(4,2);
    const uint2 tagAt = dest + uint2(3,0);
    if (!GiReservoirCount(giReservoirs[tagAt])) return;
    const float4 bounce = UnpackGiRadiance(giReservoirs[dest + uint2(0,1)], giReservoirs[dest + uint2(1,1)]);
    if (RadiancePeak(bounce.rgb) * bounce.w > limit) giReservoirs[tagAt] = 0u;
}

uint PackGiNormal(float3 normal)
{
    uint2 oct = uint2(round(saturate(PackOctNormal(normal)*0.5+0.5)*1023.0));
    return oct.x | (oct.y << 10u);
}

float3 GiNormal(uint code)
{
    return UnpackOctNormal(float2(code & 1023u,code >> 10u)*(2.0/1023.0)-1.0);
}

// Encode the next vertex with an 8-bit cosine direction index and
// an 8-bit distance. Both traversals use the stored quantized axis.
RayDesc GiTailRay(float3 position, float3 axis, uint tail)
{
    uint seed = tail & 255u;
    float2 uv = float2(frac(float(seed)*0.61803399), (float(seed)+0.5)/256.0);
    RayDesc ray;
    float bias = OriginBias(position,0.0);
    ray.Origin = position + bias*axis;
    ray.Direction = DiffuseDirection(axis,uv);
    ray.TMin = bias*0.5;
    ray.TMax = (tail >> 8u) ? float(tail >> 8u)/32.0 + 0.021 : 7.95;
    return ray;
}

// Stamp the quantized endpoint that will be reconstructed next frame.
uint GiTailStamp(RayDesc ray, uint tail)
{
    return Hash(LightingStamp(ray.Origin + ray.Direction*(float(tail >> 8u)/32.0)));
}

void ExtendGi(inout GiPath path, HitInfo hit, float3 axis, uint seed, inout uint tailStamp)
{
    if (!hit.staticBuilding || hit.foliage || hit.t > 6.0 || hit.metallic > 0.1 ||
        hit.roughness < 0.45 || budgetPressure >= 0.75 || (seed & 7u)) return;
    uint index = (seed >> 3u) & 255u;
    RayDesc ray = GiTailRay(path.position,axis,index);
    CountEvent(57);
    float d;
    HitInfo terminal = (HitInfo)0;
    const bool useProbes = !(qualityFlags & (DisableContactGI | DisableProbeReturn)) && probeHistory && budgetPressure < 0.5;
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
    bool seen = ScreenLightAt(pos,EyePosition(),0.05,false,false,light,confidence,
        ScreenFilterDiffuse,useProbes ? 0.0 : GiTailConfidence);
    if (!seen || confidence < GiTailConfidence)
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
    const float3 albedo = saturate(hit.albedo);
    const float3 local = LimitGiRadiance(light,GiIncidentLimit)*albedo;
    const float gain = 0.16 * GiBounceGain / ((1.0+0.08*hit.t*hit.t)*(1.0+0.1*d*d));
    [branch] if (!GiTailContributes(RadiancePeak(local),gain)) return;
    const float3 estimate = CachedBounce(path.position,hit.worldNormal)*albedo;
    const float3 detail = max(0.0,local-estimate);
    if (!GiTailContributes(RadiancePeak(detail),gain)) return;
    path.radiance = LimitGiRadiance(max(0.0,path.radiance + gain*detail),GiBounceLimit);
    path.tail = index | (uint(round(d*32.0)) << 8u);
    tailStamp = GiTailStamp(ray,path.tail);
}

float3 ResampleGi(uint2 cell, LightingProjection prior, float3 origin, float3 n,
    RayDesc ray, HitInfo hit, float3 fresh, inout uint state, inout float bounceDistance)
{
    CountEvent(24);
    if (hit.dynamic || hit.t < 0.15 || hit.roughness < 0.24) return fresh;
    if (prior.reactive > 0.2) return fresh;
    if (!(dot(hit.worldNormal,-ray.Direction) > 0.0) || !all(isfinite(fresh))) return fresh;
    GiPath chosen;
    // At grazing incidence even a single octahedral rounding step can
    // double the cosine. Form both sides of the Jacobian from the same
    // stored normal and world-space endpoint, including position rounding.
    chosen.position = origin + ray.Direction * hit.t;
    precise float3 segment = chosen.position - origin;
    chosen.normalOct = PackGiNormal(hit.worldNormal);
    const float3 freshAxis = GiNormal(chosen.normalOct);
    chosen.radiance = fresh;
    chosen.geometry = GiProjectedGeometry(dot(n,segment),dot(freshAxis,-segment),dot(segment,segment));
    chosen.age = 0;
    if (!(chosen.geometry >= 1e-5)) return fresh;
    bool extended = !(qualityFlags & DisableExtendedGI);
    chosen.tail = 0u;
    uint chosenStamp = 0u;
    if (extended && RadiancePeak(fresh) > 0.001) ExtendGi(chosen,hit,freshAxis,Hash(state ^ 0x772ab931u),chosenStamp);
    float sum = RadiancePeak(chosen.radiance);
    uint samples = 1;
    if (giMode == RasterGiReuse && prior.depth > 0.0)
    {
        const int2 center = prior.cell;
        const int2 side = (frame & 1u) ? int2(1,0) : int2(0,1);
        const int2 offset = (frame & 2u) ? side : -side;
        uint candidates = GiCandidateCount(budgetPressure,extended,false);
        const uint noisyCount = GiCandidateCount(budgetPressure,extended,true);
        const bool canReduce = candidates > 1u && prior.reactive < 0.02;
        // Spend reconnection tests on noisy receivers. Uninitialised history,
        // disocclusions and large movements keep the pressure-based policy.
        [branch] if ((canReduce || noisyCount > candidates) && !(qualityFlags & DisableAdaptiveGI) &&
            !(passOptions.w & DenoiseDiffuseGi) && HasShortLightingHistory() && (flags & FlagAdaptive) &&
            UseGiVariance(all(center == int2(cell)),prior.speed,prior.nearest.x))
        {
            uint originalCandidates = candidates;
            float4 moments = oldFastLighting[cell];
            float noise = 0.006 + 0.04 * RadiancePeak(abs(moments.rgb));
            if (canReduce && moments.w >= 0.0 && moments.w < noise*noise)
                candidates = 1u;
            else if (moments.w > 4.0*noise*noise)
                candidates = noisyCount;
            if (candidates < originalCandidates) CountEvent(62);
            if (candidates > originalCandidates) CountEvent(63);
        }
        // Keep lanes on the same proposal even if some centres miss.
        // ProjectLighting already checked the centre's bounds and surface.
        [loop] for (uint j = 0; j < candidates; ++j)
        {
            int2 tap = center;
            [branch] if (j == 0u)
            {
                if (!CompatibleGiSurface(prior.nearest.x)) continue;
            }
            else
            {
                tap += j == 1u ? offset : int2(-offset.y,offset.x);
                if (!InsideLightingGrid(tap)) continue;
            }
            int2 a = tap * int2(4,2);
            uint tag = oldGiReservoirs[a + int2(3,0)];
            uint count = min(GiReservoirCount(tag), j == 0 ? 4u : 1u);
            uint age = GiReservoirAge(tag);
            [branch] if (!count || age >= 4u) continue;
            // TraceDiffuseHits writes the tag for every cell. Empty and
            // expired neighbours need neither depth nor normal decoding.
            [branch] if (j != 0u)
            {
                float agreement = MatchLightingSurface(tap,prior.depth,n,prior.category).x;
                if (!CompatibleGiSurface(agreement)) continue;
            }
            GiPath candidate = (GiPath)0;
            candidate.position = asfloat(uint3(oldGiReservoirs[a], oldGiReservoirs[a + int2(1,0)],
                oldGiReservoirs[a + int2(2,0)]));
            float3 d = candidate.position - origin;
            float d2 = dot(d,d);
            if (!(d2 >= 0.0225 && d2 <= ray.TMax * ray.TMax)) continue;
            candidate.normalOct = tag & GiNormalMask;
            const float3 axis = GiNormal(candidate.normalOct);
            candidate.geometry = GiProjectedGeometry(dot(n,d),dot(axis,-d),d2);
            uint data = oldGiReservoirs[a + int2(2,1)];
            candidate.tail = extended ? data >> 16u : 0u;
            float oldGeometry = extended ? f16tof32(data & 65535u) : asfloat(data);
            float jacobian = candidate.geometry / max(oldGeometry, 1e-5);
            if (!(jacobian >= 0.33 && jacobian <= 3.0)) continue;
            // Reject invalid geometry before reconstructing an extended ray.
            uint stamp = oldGiReservoirs[a + int2(3,1)];
            uint key = LightingStamp(candidate.position);
            [branch] if (candidate.tail)
                key ^= GiTailStamp(GiTailRay(candidate.position,axis,candidate.tail),candidate.tail);
            if (key != stamp) continue;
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
            if (Random(state) * sum < weight)
            {
                chosen = candidate;
                chosenStamp = stamp;
            }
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
        if (!TraceDistance(testRay,t) || abs(t-distanceToHit) > tolerance)
        {
            return fresh;
        }
        if (chosen.tail)
        {
            RayDesc link = GiTailRay(chosen.position,GiNormal(chosen.normalOct),chosen.tail);
            float lengthNow;
            if (!TraceDistance(link,lengthNow,true) ||
                abs(lengthNow-float(chosen.tail >> 8u)/32.0) > 0.02) return fresh;
            CountEvent(58);
        }
        bounceDistance = distanceToHit;
        CountEvent(26);
    }
    // Store the same energy that can reach the receiver. Otherwise a
    // large Jacobian survives the output clamp and biases the next draw.
    const float peak = max(1e-6, RadiancePeak(chosen.radiance));
    const float mean = sum / samples;
    const float normalization = GiRadianceGain(chosen.radiance,min(4.0,mean / peak),GiBounceLimit);
    uint2 dest = cell * uint2(4,2);
    uint3 rgb = f32tof16(clamp(chosen.radiance,0.0,65504.0));
    giReservoirs[dest] = asuint(chosen.position.x);
    giReservoirs[dest + uint2(1,0)] = asuint(chosen.position.y);
    giReservoirs[dest + uint2(2,0)] = asuint(chosen.position.z);
    giReservoirs[dest + uint2(3,0)] = GiReservoirTag(chosen.normalOct,chosen.age,samples);
    giReservoirs[dest + uint2(0,1)] = rgb.x | (rgb.y << 16u);
    giReservoirs[dest + uint2(1,1)] = rgb.z | (f32tof16(normalization) << 16u);
    giReservoirs[dest + uint2(2,1)] = extended ?
        (f32tof16(chosen.geometry) | (chosen.tail << 16u)) : asuint(chosen.geometry);
    // Fresh paths already carry the tail stamp. A selected historical
    // path has a complete stamp that was validated during selection.
    [branch] if (!chosen.age) chosenStamp ^= LightingStamp(chosen.position);
    giReservoirs[dest + uint2(3,1)] = chosenStamp;
    return chosen.radiance * normalization;
}

float DiffuseRayReach()
{
    return DiffuseReach((flags & FlagAmbientOcclusion) != 0u, (flags & FlagDiffuseGI) != 0u,
        (flags & FlagEmissive) != 0u, (flags & FlagHasEmissive) != 0u);
}

RayDesc DiffuseSegment(float3 origin, float3 direction)
{
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = DiffuseRayMin;
    ray.TMax = DiffuseRayReach();
    return ray;
}

RayDesc DiffuseRay(uint2 cell, float3 origin, float3 n)
{
    uint key = cell.x + cell.y * ((renderSize.x + 1u) >> 1u);
    return DiffuseSegment(origin, DiffuseDirection(n, DiffuseSample(key)));
}

// A five-frame cycle visits all four receiver offsets. Nonadjacent
// phases force a fresh trace after every reused sample, even as pressure changes.
bool TryReuseLighting(uint2 cell, uint2 pixel, float3 relative, float dist, float3 n)
{
    // A reused signed correction has no diffuse sample for REBLUR.
    if (passOptions.w & DenoiseDiffuseGi) return false;
    const uint required = FlagDiffuseGI | 0x80000000u;
    if (changedCoverage || (flags & required) != required || !(passOptions.w & HasSurfaceHistory) ||
        !HasShortLightingHistory() || (qualityFlags & DisableLightingReuse) ||
        !CanReuseReceiverLighting(passOptions.w) || debugView || areaCount ||
        dist < 12.0 || dist > reuseDistance) return false;
    if ((passOptions.w & SunShadowPass) && !CanSkipSunPass(dist,SunShadowPhase(frame,cell.x,cell.y))) return false;
    const uint phase = (frame + (cell.x >> 3u) + 2u * (cell.y >> 3u)) % 5u;
    const bool adaptive = !(qualityFlags & DisableAdaptiveGI) && (flags & FlagAdaptive);
    const bool distant = dist > 35.0;
    if (distant && (!adaptive || phase != 0u)) return false;
    if (phase != 0u && !(phase == 2u && (adaptive || budgetPressure >= 0.5))) return false;
    int2 tile = int2(floor((EyePosition().xy + relative.xy - gridOrigin.xy) / 24.0));
    if (any(tile < 0) || any(tile >= 16)) return false;
    uint i = tile.y * 16 + tile.x;
    // A changed world cell invalidates every receiver in it. Test the
    // constant buffer before fetching either per-pixel history guide.
    [branch] if (!(cellKeys[i >> 2u][i & 3u] & 0x80000000u)) return false;
    const uint category = LightingMaterialClass(pixel);
    if (ReceiverReactivity(pixel) > 0.02 || category == 2u) return false;
    float2 velocity;
    if (!ReadReceiverVelocity(pixel,velocity)) return false;
    float2 motion = velocity * float2(renderSize);
    if (dot(motion,motion) > 1.25*1.25) return false;
    const float2 projected = ReceiverRaster(pixel,velocity);
    int2 previousCell;
    if (!PreviousCell(projected,previousCell) || any(previousCell != int2(cell))) return false;
    // Skipping all rays needs evidence that the receiver stayed in the world.
    const float4 prev = mul(relativeWorldToPreviousClip,float4(relative,1.0));
    const float depth = prev.w;
    if (!(depth > 0.01)) return false;
    const float2 camera = PreviousRaster(prev);
    if (!InsidePreviousRaster(camera) || !ScreenContactMatches(camera.x,camera.y,projected.x,projected.y)) return false;
    float4 guide = previousSurface[cell];
    if (LightingHistoryClass(asuint(guide.w)) != category) return false;
    float luma = dot(max(sceneColor[pixel].rgb, 0.0), float3(0.2126,0.7152,0.0722));
    if (!(abs(guide.z - depth) <= depth * 0.002 && dot(UnpackOctNormal(guide.xy), n) >= 0.99 &&
        abs(LightingGuideLuma(guide.w) - luma) <= 0.04 * max(luma, 0.1))) return false;
    float4 recent = oldFastLighting[cell], slow = previousLighting[cell];
    const bool convergedOnly = adaptive && (distant || (phase == 2u && budgetPressure < 0.5));
    if (!all(isfinite(slow)) || !all(isfinite(recent)) ||
        !StableLightingVariance(recent.a,RadiancePeak(abs(recent.rgb)),adaptive,convergedOnly) ||
        !(RadiancePeak(abs(recent.rgb - slow.rgb)) < 0.02)) return false;
    const bool separate = (passOptions.w & HasReceiverMaterials) != 0u;
    uint visibility = 0u;
    [branch] if (separate) visibility = receiverMaterials[VisibilityIndex(cell,parity ^ 1u)];
    if (convergedOnly)
    {
        // Reserve the extra phase for converged patches away from penumbrae.
        float4 prior = UnpackRgba8(visibility);
        float shadow = slow.a + (RadiancePeak(prior.rgb) + prior.a);
        if (shadow > 0.05 && shadow < 0.55) return false;
    }

    // A view-sensitive path needs a fresh sample even on a stable wall.
    if (passOptions.w & SeparateGlossyGi)
    {
        if (giMode != RasterGiReuse) return false;
        if (oldGiReservoirs[GlossyGiAddress(cell)]) return false;
        ClearGlossyGi(cell);
    }

    // All four outputs belong to this cell. Reuse the values validated
    // above before ray sorting. Later passes skip this tag, including
    // the eager clear. Only a fresh sun query can certify a building.
    lightingDelta[cell] = slow;
    fastLighting[cell] = recent;
    lightingSurface[cell] = float4(PackOctNormal(n),dot(worldToClip[3].xyz,relative),
        asfloat(LightingHistoryWord(asuint(luma),category)));
    if (separate) receiverMaterials[VisibilityIndex(cell,parity)] = visibility;
    CountEvent(60);
    return true;
}

RWStructuredBuffer<PreparedReceiver> preparedReceivers : register(u35);

// Share one short connection between ambient visibility and diffuse light.
// Keep the full query for missing depth, moving sources and emissive-only
// paths, which need an independent occluder for the light stack.
bool ScreenDiffuse(float3 start, float3 direction, float maxDistance, out ScreenHit hit)
{
    hit = (ScreenHit)0;
    bool gi = (flags & FlagDiffuseGI) != 0u;
    if (debugView || (gi ? (flags & FlagScreenGI) != 0u :
        !(flags & FlagAmbientOcclusion) || (flags & FlagScreenAO))) return false;
    if (dot(start,start) > 18.0*18.0) return false;
    float reach = gi ? clamp(screenGIRayLength,1.8,3.0) : 1.8;
    if (!StaticScreenContact(start,direction,min(maxDistance,reach),6u,0.05,hit)) return false;
    CountEvent(70);
    return true;
}

void StoreScreenDiffuse(uint2 at, ScreenHit screen)
{
    // Both pixel coordinates fit in one word at every D3D12 texture size.
    // Keep the accepted cosine at full precision for AO and GI contact.
    giReservoirs[at] = asuint(screen.travel);
    giReservoirs[at+uint2(1,0)] = screen.pixel.x | (screen.pixel.y << 16u);
    giReservoirs[at+uint2(2,0)] = asuint(screen.facing);
    giReservoirs[at+uint2(3,0)] = ScreenDiffuseTag;
}

ScreenHit LoadScreenDiffuse(uint2 at)
{
    ScreenHit screen = (ScreenHit)0;
    screen.travel = asfloat(giReservoirs[at]);
    uint coords = giReservoirs[at+uint2(1,0)];
    screen.pixel = uint2(coords & 65535u,coords >> 16u);
    screen.facing = asfloat(giReservoirs[at+uint2(2,0)]);
    return screen;
}

// The current GI reservoir doubles as an eight-word hit record before
// resampling. Invalid and recycled tags never refer to a real instance.
bool GatherDiffuseRay(uint2 cell, out RayDesc ray, out uint inactiveTag)
{
    inactiveTag = (qualityFlags & DisablePreparedReceivers) ? 0u : InvalidDiffuseTag;
    ray = (RayDesc)0;
    if (any(cell * 2u >= renderSize)) return false;
    uint2 pixel = LightingPixel(cell);
    const uint packed = rasterSurfaces[SurfaceIndex(pixel)];
    if (!(packed & LightSurface))
    {
        inactiveTag = NoLightingReceiverTag;
        return false;
    }
    bool valid;
    float3 relative = RelativeWorldAt(int2(pixel),valid);
    float dist = length(relative);
    if (!valid || dist >= LightingRange(budgetPressure)) return false;
    const float3 n = ReceiverNormal(packed,FacingGBufferNormal(int2(pixel),relative));
    if (TryReuseLighting(cell,pixel,relative,dist,n))
    {
        inactiveTag = ReusedDiffuseTag;
        return false;
    }
    const bool checkerInactive = (passOptions.w & NrdCheckerboard) && !NrdDiffuseActiveCell(cell.x, cell.y, frame);
    // Keep the queue camera-relative through sorting and the screen test.
    // Inactive NRD checkerboard cells only need receiver position/normal for direct shadows.
    if (!checkerInactive)
        ray = DiffuseRay(cell,RelativeLightingOrigin(relative,n,dist),n);
    if (!(qualityFlags & DisablePreparedReceivers))
    {
        PreparedReceiver receiver;
        receiver.relative = relative;
        receiver.normal = n;
        receiver.direction = ray.Direction;
        preparedReceivers[ReceiverIndex(cell)] = receiver;
    }
    if (checkerInactive)
    {
        inactiveTag = CheckerboardDiffuseTag;
        return false;
    }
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
    RecordWave(uint3(group.x,group.y,lane),DiffuseWave);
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
    if (!(disabledOptimizations & DisableSort))
    {
        const uint partition = (qualityFlags & DisablePairedQueues) ? lane >> 6u : 0u;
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
                if (votes.x) InterlockedAdd(diffuseBins[baseBin],votes.x,base.x);
                if (votes.y) InterlockedAdd(diffuseBins[baseBin+1u],votes.y,base.y);
            }
            uint2 prefix = WaveReadLaneFirst(base) + WavePrefixSum(vote);
            before = prefix[bin >> 2u];
        }
        else if (live)
            InterlockedAdd(diffuseBins[baseBin + (bin >> 2u)],1u << shift,before);
        GroupMemoryBarrierWithGroupSync();
        const DiffuseQueueRange queue = DiffuseOctantRange(diffuseBins[baseBin],diffuseBins[baseBin+1u],bin);
        if (live)
        {
            const uint rank = firstLane + queue.offset + ((before >> shift) & 255u);
            diffuseOrigins[rank] = ray.Origin;
            diffuseDirections[rank] = ray.Direction;
            diffuseOwners[rank] = lane;
        }
        GroupMemoryBarrierWithGroupSync();
        if (lane >= firstLane + queue.count) return;
        uint owner = diffuseOwners[lane];
        cell = first + uint2((owner & 7u) + ((owner >> 6u) * 8u), (owner >> 3u) & 7u);
        ray = DiffuseSegment(diffuseOrigins[lane], diffuseDirections[lane]);
    }
    else if (!live) return;
    uint2 at = cell * uint2(4,2);
    ScreenHit screen;
    if (ScreenDiffuse(ray.Origin,ray.Direction,ray.TMax,screen))
    {
        StoreScreenDiffuse(at,screen);
        return;
    }
    const bool distantDiffuse = dot(ray.Origin,ray.Origin) > (8.0 * 8.0);
    ray.Origin += EyePosition();
    [branch] if (distantDiffuse)
    {
        RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_FORCE_OPAQUE> q;
        q.TraceRayInline(scene, RAY_FLAG_NONE, WorldMask, ray);
        q.Proceed();
        if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
        {
            giReservoirs[at+uint2(3,0)] = 0u;
            return;
        }
        float t = q.CommittedRayT();
        float2 bary = q.CommittedTriangleBarycentrics();
        const bool needLocal = (q.CommittedInstanceContributionToHitGroupIndex() & LocalHitPosition) != 0u;
        giReservoirs[at] = asuint(t);
        giReservoirs[at+uint2(1,0)] = asuint(bary.x);
        giReservoirs[at+uint2(2,0)] = asuint(bary.y);
        giReservoirs[at+uint2(3,0)] = DiffuseHitTag(q.CommittedInstanceID(),q.CommittedTriangleFrontFace(),needLocal);
        giReservoirs[at+uint2(0,1)] = q.CommittedPrimitiveIndex();
        [branch] if (needLocal)
        {
            float3 local = mul(q.CommittedWorldToObject3x4(),float4(ray.Origin+ray.Direction*t,1));
            giReservoirs[at+uint2(1,1)] = asuint(local.x);
            giReservoirs[at+uint2(2,1)] = asuint(local.y);
            giReservoirs[at+uint2(3,1)] = asuint(local.z);
        }
        return;
    }
    RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    q.TraceRayInline(scene, RAY_FLAG_NONE, WorldMask, ray);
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
    const bool needLocal = (q.CommittedInstanceContributionToHitGroupIndex() & LocalHitPosition) != 0u;
    giReservoirs[at] = asuint(t);
    giReservoirs[at+uint2(1,0)] = asuint(bary.x);
    giReservoirs[at+uint2(2,0)] = asuint(bary.y);
    giReservoirs[at+uint2(3,0)] = DiffuseHitTag(q.CommittedInstanceID(),q.CommittedTriangleFrontFace(),needLocal);
    giReservoirs[at+uint2(0,1)] = q.CommittedPrimitiveIndex();
    [branch] if (needLocal)
    {
        float3 local = mul(q.CommittedWorldToObject3x4(),float4(ray.Origin+ray.Direction*t,1));
        giReservoirs[at+uint2(1,1)] = asuint(local.x);
        giReservoirs[at+uint2(2,1)] = asuint(local.y);
        giReservoirs[at+uint2(3,1)] = asuint(local.z);
    }
}

bool ShadeDiffuseHit(uint2 cell, uint tag, RayDesc ray, bool coarse, inout HitInfo hit)
{
    uint2 at = cell * uint2(4,2);
    if (!tag) return false;
    uint instanceId = (tag & 65535u)-1u;
    hit.frontFace = (tag & 65536u) != 0u;
    hit.t = asfloat(giReservoirs[at]);
    float2 bary = asfloat(uint2(giReservoirs[at+uint2(1,0)],giReservoirs[at+uint2(2,0)]));
    uint primitiveId = giReservoirs[at+uint2(0,1)];
    // The unused words may still contain the previous reservoir.
    float3 local = 0.0;
    [branch] if (tag & DiffuseLocalPosition)
        local = asfloat(uint3(giReservoirs[at+uint2(1,1)],giReservoirs[at+uint2(2,1)],giReservoirs[at+uint2(3,1)]));
    return ResolveMaterial(ray,coarse,hit,instanceId,primitiveId,bary,InstanceTransform(instanceId),local);
}

void ClearLightingSample(uint2 cell)
{
    ClearGlossyGi(cell);
    lightingDelta[cell] = 0.0;
    StoreReceiverOcclusion(cell,0.0);
    if (passOptions.y) fastLighting[cell] = float4(0,0,0,MissingLightingSample);
    if (flags & FlagLightingHistory) lightingSurface[cell] = 0.0;
}

// Incoming radiance reflected by a nearby glossy surface onto the
// diffuse receiver. Keep this view-dependent term out of GI reservoirs.
float3 GlossyTransfer(HitInfo hit, float3 at, float3 incoming, float cosine, float3 baseLight)
{
    if ((qualityFlags & DisableGlossyTransfer) || hit.t >= GlossyTransferLimit || hit.roughness >= 0.39 || cosine < 0.04 ||
        hit.foliage || hit.ticker || budgetPressure >= 0.6) return 0.0;
    float3 f0 = lerp(hit.specular.xxx,saturate(hit.albedo),hit.metallic);
    float3 response = f0 + (1.0-f0)*pow(1.0-cosine,5.0);
    if (RadiancePeak(response) < 0.055) return 0.0;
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
    // Transmission can only attenuate individual channels. Skip the pane
    // query if even a clear path adds nothing over the existing lighting.
    const float3 baseline = max(baseLight,ambientColor*ambientScale);
    [branch] if (!any(source > baseline)) return 0.0;
    source *= PaneTransmission(link,link.TMax);
    float3 extra = max(0.0,source - baseline);
    return LimitRadiance(extra*response,0.45) * (1.0-smoothstep(0.18,0.39,hit.roughness)) *
        LightingDetailWeight(hit.t,GlossyTransferLimit);
}
