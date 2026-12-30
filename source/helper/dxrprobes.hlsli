// Compact the existing update set before tracing. With 75% history reuse,
// six serial traces per surviving lane would leave most lanes idle.
groupshared uint probeCount;
groupshared uint probeJobs[64];
groupshared float probeMoments[384];

[numthreads(8,8,1)]
void UpdateProbes(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex)
{
    RecordWave(id,ProbeWave);
    if (lane == 0u) probeCount = 0u;
    GroupMemoryBarrierWithGroupSync();
    const float spacing = ProbeSpacing;
    const int3 tag = ProbeBase() + int3(id);
    const uint2 address = ProbeAddress(tag);
    const float4 tagValue = ProbeTag(tag);
    bool valid = false;
    // An 11-bit stamp is exact in FP16. A collision only delays refresh.
    float epoch = float(Hash(LightingStamp(float3(tag)*spacing)) & 2047u);
    float4 oldMoments = float4(0.0,0.0,0.0,epoch);
    if (probeHistory)
    {
        float4 oldTag = probeAtlas[address];
        valid = all(oldTag == tagValue);
        oldMoments = probeAtlas[address+uint2(7,0)];
    }
    bool changed = oldMoments.w != epoch;
    uint state = Hash(1u + ProbeSampleIndex(address.x,address.y) + frame * 0x9e3779b9u);
    // Give near-field probes more updates at the same expected budget.
    // The central 8x8x4 cells are exactly one eighth of the grid.
    bool nearEye = all(id.xy >= 4u) && all(id.xy < 12u) && id.z >= 2u && id.z < 6u;
    float skipRate = (flags & FlagAdaptive) ? (nearEye ? 0.40 : 0.80) : 0.75;
    const float probePressure = (flags & FlagAdaptive) ? max(budgetPressure, 0.55) : budgetPressure;
    bool update = !valid || Random(state) >= skipRate * probePressure;
    // Transfer slots from unchanged probes to changed neighbours. Keep
    // newly exposed cells and the exact per-wave ray budget even in traffic.
    if ((flags & FlagAdaptive) && probePressure > 0.0)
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
    float4 oldTail = 0.0;
    if (valid) oldTail = probeAtlas[address+uint2(8,0)];
    if (update)
    {
        // Load both packed texels once per valid cell. After the group
        // barrier each compacted ray owns one distinct moment slot.
        if (valid)
        {
            [unroll] for (uint j = 0u; j < 3u; ++j)
            {
                probeMoments[lane*6u+j] = oldMoments[j];
                probeMoments[lane*6u+j+3u] = oldTail[j];
            }
        }
        // Reserve one contiguous run per active wave, including partial waves.
        const uint lanes = WaveActiveCountBits(true);
        uint start = 0u;
        if (WaveIsFirstLane()) InterlockedAdd(probeCount, lanes, start);
        const uint slot = WaveReadLaneFirst(start) + WavePrefixCountBits(true);
        probeJobs[slot] = lane | (valid ? 64u : 0u) | (changed ? 128u : 0u);
    }
    else
    {
        [unroll] for (uint j = 1u; j <= 6u; ++j)
            nextProbeAtlas[address + uint2(j,0)] = probeAtlas[address + uint2(j,0)];
        nextProbeAtlas[address+uint2(7,0)] = oldMoments;
        nextProbeAtlas[address+uint2(8,0)] = oldTail;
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
        const int3 cell = ProbeBase() + int3((id.xy & ~7u) + uint2(item & 7u, (item >> 3u) & 7u), id.z);
        const uint2 base = ProbeAddress(cell);
        const float3 origin = float3(cell) * spacing;
        const float3 axis = k < 2u ? float3(1,0,0) : (k < 4u ? float3(0,1,0) : float3(0,0,1));
        RayDesc ray;
        ray.Origin = origin;
        ray.Direction = DiffuseDirection((k & 1u) ? -axis : axis, DiffuseSample(ProbeSampleIndex(base.x,base.y) + k));
        ray.TMin = 0.04;
        ray.TMax = ProbeRayReach;
        HitInfo hit;
        float3 incident = lerp(skyHorizonColor, skyZenithColor, saturate(ray.Direction.z)) * saturate(ray.Direction.z);
        float d = ray.TMax;
        if (TraceMaterial(ray, RAY_FLAG_FORCE_OPAQUE, true, hit))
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
        const uint momentIndex = (item & 63u)*6u + k;
        float moment = value.w*value.w;
        if (keep)
        {
            const float4 old = probeAtlas[at];
            float blend = (item & 128u) ? 0.22 : (abs(old.w - d) > spacing ? 0.16 : 0.08);
            value = lerp(old,value,blend);
            moment = lerp(probeMoments[momentIndex],moment,blend);
        }
        nextProbeAtlas[at] = value;
        probeMoments[momentIndex] = moment;
    }
    GroupMemoryBarrierWithGroupSync();
    if (update)
    {
        uint j = lane*6u;
        nextProbeAtlas[address+uint2(7,0)] = float4(probeMoments[j],probeMoments[j+1],probeMoments[j+2],epoch);
        nextProbeAtlas[address+uint2(8,0)] = float4(probeMoments[j+3],probeMoments[j+4],probeMoments[j+5],0.0);
    }
}

float3 ProbeLight(float3 position, float3 normal)
{
    if (!probeHistory) return 0.0;
    const float spacing = ProbeSpacing;
    const float3 coord = (position + normal * 0.15) / spacing;
    const float fade = ProbeHistoryWeight(coord);
    if (fade <= 0.0) return 0.0;
    const int3 low = int3(floor(coord));
    const float3 fraction = frac(coord);
    // Both Z layers share the same four columns. Hash each axis endpoint
    // once while retaining the original corner order and facing rejection.
    const uint2 xKeys = uint2(ProbeTagX(asuint(low.x)),ProbeTagX(asuint(low.x)+1u));
    const uint2 yKeys = uint2(ProbeTagY(asuint(low.y)),ProbeTagY(asuint(low.y)+1u));
    float3 sum = 0.0;
    float weights = 0.0;
    [loop]
    for (uint k = 0; k < 8u; ++k)
    {
        const int3 corner = int3(k & 1u, (k >> 1u) & 1u, k >> 2u);
        const int3 cell = low + corner;
        const float3 tri = lerp(1.0 - fraction, fraction, float3(corner));
        const float probeWeight = tri.x * tri.y * tri.z;
        const float3 delta = float3(cell) * spacing - position;
        const float dist = max(0.01, length(delta));
        const float3 dir = delta / dist;
        const uint2 base = ProbeAddress(cell);
        // Reject only exact zero weights before fetching the directional lobes.
        const float facing = probeWeight * saturate(0.35 + dot(dir,normal));
        [branch] if (facing == 0.0) continue;
        const uint columnKey = (corner.x ? xKeys.y : xKeys.x) ^ (corner.y ? yKeys.y : yKeys.x);
        if (any(probeAtlas[base] != ProbeTag(cell,columnKey))) continue;
        float visibility = DirectionalVisibility(base,dir,dist);
        const float w = facing * visibility;
        [branch] if (w == 0.0) continue;
        sum += w * ProbeRadiance(base,normal);
        weights += w;
    }
    return sum * (fade / max(0.08, weights));
}
