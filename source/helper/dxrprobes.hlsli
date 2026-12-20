// Compact the existing update set before tracing. With 75% history reuse,
// six serial traces per surviving lane would leave most lanes idle.
groupshared float probeDepths[64*6];
groupshared uint probeCount;
groupshared uint probeJobs[64];
groupshared float probeMoments[384];

[numthreads(8,8,1)]
void UpdateProbes(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex)
{
    if (lane == 0u) probeCount = 0u;
    GroupMemoryBarrierWithGroupSync();
    const uint level = 1u;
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
    bool update = !valid || Random(state) >= skipRate * budgetPressure;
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
            if (EnvironmentSky(ray.Direction,sky)) incident = sky*saturate(ray.Direction.z);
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
            if (QueryBlocker(position,dir,dist-0.03,building,key,0.035))
            {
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
