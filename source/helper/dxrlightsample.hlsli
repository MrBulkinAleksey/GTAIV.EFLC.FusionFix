uint CameraLoad()
{
    return (hybridInfo.x >> HybridPressureShift) & HybridPressureMask;
}

struct LightDraws
{
    float4 low, high;
    uint remaining, count, seed;
    float jitter;
};

LightDraws BeginDraws(inout LightIterator it, float3 n, bool enabled, bool primary, uint seed)
{
    LightDraws d = (LightDraws)0;
    if (!enabled || !(hybridInfo.y & SampleTree) || !it.tree || !it.cluster ||
        (disabledOptimizations & 4096u)) return d;
    uint candidates = 0u;
    float4 lowCount = 0.0, highCount = 0.0;
    [unroll] for (uint w=0u; w<8u; ++w)
    {
        if (!(it.pendingWords & (1u<<w))) continue;
        uint eligible = proposalMasks[w>>2u][w&3u];
        uint count = countbits(sharedLightGrid[it.cluster-1u+w] & eligible);
        if (!count) continue;
        candidates += count;
        float4 lo = proposalNodes[w*2u], hi = proposalNodes[w*2u+1u];
        float3 a = lo.xyz-it.position, b = hi.xyz-it.position;
        float3 delta = max(0.0,max(a,-b));
        float range = saturate(1.0-dot(delta,delta)*hi.w*hi.w);
        float facing = dot(max(a*n,b*n),float3(1,1,1)) > 0.0 ? 1.0 : 0.0;
        float mass = lo.w*range*range*facing*float(count)/float(countbits(eligible));
        if (w<4u) { d.low[w&3u]=mass; lowCount[w&3u]=count; }
        else { d.high[w&3u]=mass; highCount[w&3u]=count; }
    }
    // Change the draw count before building the proposal. NextDraw uses
    // this same count for stratification and inverse-probability weights.
    uint level = CameraLoad();
    uint budget = primary ? 6u : 3u;
    if (level >= 3u)
    {
        if (primary) budget = level >= 6u && parity == 21u ? 3u : 4u;
        else budget = level >= 7u && parity == 21u ? 1u : 2u;
    }
    if (candidates < 2u*budget) return d;
    // One quarter uniform by light count keeps every nonempty leaf reachable.
    float floorMass = max(1e-8,dot(d.low+d.high,float4(1,1,1,1))/(3.0*candidates));
    d.low += lowCount*floorMass;
    d.high += highCount*floorMass;
    SamplingEvent(2u);
    if (level >= 3u) SamplingEvent(ReducedDraws);
    it.sampleTree = true;
    d.count = budget;
    d.remaining = budget;
    d.seed = Hash(seed ^ 0x952ec31du);
    d.jitter = Random(d.seed);
    return d;
}

float PairScore(uint id, float3 position, float3 normal)
{
    LocalLight lamp = lights[id];
    float3 delta = lamp.position-position;
    float d2 = max(0.04,dot(delta,delta));
    float range = saturate(1.0-d2*lamp.inverseRadius*lamp.inverseRadius);
    return RadiancePeak(lamp.color)*range*range*saturate(dot(delta,normal)*rsqrt(d2))/d2;
}

bool NextDraw(inout LightIterator it, inout LightDraws d, out uint id, out float correction, float3 normal, uint blockedLamp = 256u)
{
    correction = 1.0;
    if (NextLight(it,id)) return true;
    if (!d.remaining) return false;
    SamplingEvent(3u);
    --d.remaining;
    // Stratify the root CDF and descend three levels. The final draw is
    // uniform among live cluster bits in the selected leaf.
    float left = dot(d.low,float4(1,1,1,1)), right = dot(d.high,float4(1,1,1,1));
    float total = left+right;
    float u = (float(d.remaining)+d.jitter)/float(d.count)*total;
    bool upper = right > 0.0 && u >= left;
    float4 m = upper ? d.high : d.low;
    if (upper) u -= left;
    bool pairHigh = m.z+m.w > 0.0 && u >= m.x+m.y;
    float2 pairMass = pairHigh ? m.zw : m.xy;
    if (pairHigh) u -= m.x+m.y;
    uint w = (upper ? 4u : 0u)+(pairHigh ? 2u : 0u)+(pairMass.y > 0.0 && u>=pairMass.x ? 1u : 0u);
    uint bits = sharedLightGrid[it.cluster-1u+w] & proposalMasks[w>>2u][w&3u];
    uint count = countbits(bits);
    if (!count) return false;
    float draw = Random(d.seed)*count;
    uint k = min(count-1u,uint(draw));
    // Keep the leaf mass and number of draws. Pair consecutive live slots
    // inside it. The odd final slot and all unrelated pairs stay uniform.
    bool paired = (blockedLamp < 256u || CameraStudyEnabled(StudyPairLights)) && (k^1u) < count;
    if (paired) k &= ~1u;
    float within = (draw-float(k))*0.5;
    [loop] while (k>0u) { bits &= bits-1u; --k; }
    uint slot = 32u*w+firstbitlow(bits);
    id = lightOrder[slot>>2u][slot&3u];
    correction = (total/m[w&3u])*float(count)/float(d.count);
    [branch] if (paired)
    {
        uint nextSlot = 32u*w+firstbitlow(bits & (bits-1u));
        uint other = lightOrder[nextSlot>>2u][nextSlot&3u];
        if (id == blockedLamp || other == blockedLamp)
        {
            SamplingEvent(LampPair);
            if (within >= LampPairProbability(id == blockedLamp)) id = other;
            correction *= LampPairCorrection(id == blockedLamp);
            if (id == blockedLamp) SamplingEvent(LampRetry);
        }
        else if (CameraStudyEnabled(StudyPairLights))
        {
            SamplingEvent(ScoredPair);
            float p = PairProbability(PairScore(id,it.position,normal),PairScore(other,it.position,normal));
            bool takeSecond = within >= p;
            if (takeSecond) id = other;
            correction *= 0.5/(takeSecond ? 1.0-p : p);
        }
        else if (within >= 0.5) id = other;
    }
    return true;
}

// Keep unscaled target power for the final visibility estimator. Only the
// stream weight includes 1/(drawCount * proposalProbability).
void OfferLight(inout uint seed, uint id, float score, float attenuation, float correction,
    inout float total, inout uint chosen, inout float target, inout float value)
{
    float mass = score*correction;
    if (mass <= 0.0) return;
    total += mass;
    if (Random(seed)*total < mass)
    {
        chosen = id;
        target = score;
        value = attenuation;
    }
}
