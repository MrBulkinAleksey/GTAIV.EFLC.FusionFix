RWStructuredBuffer<uint> rasterEndpoints : register(u43);
struct PathState
{
    float3 origin;
    uint direction;
    uint2 weightCone;
};
RWStructuredBuffer<PathState> pathStates : register(u64);
RWStructuredBuffer<uint> continuations : register(u65);

// Glossy producers own their pixel's path slot until shading emits
// a continuation. Keep the exact sampled direction, RNG and cone.
// A refracted hit needs all three displacement words. Only that case
// uses the current (unpublished) specular signal for the BSDF weight.
void StoreGlossySample(uint index, uint2 p, inout HitPacket packet, RayDesc ray,
    float3 weight, float spread, float confidence, uint seed)
{
    PathState state;
    if (ray.TMax > 64.0) packet.flags |= PacketLongRange;
    state.origin = ray.Direction;
    state.direction = seed;
    state.weightCone = asuint(float2(spread,confidence));
    pathStates[index] = state;
    if ((packet.flags & PacketFound) && any(packet.shift != 0.0))
    {
        packet.flags |= PacketBent;
        float4 value = float4(min(weight,65504.0),0.0);
        if (frame&1u) rasterSpecHistoryB[p] = value;
        else rasterSpecHistoryA[p] = value;
    }
    else packet.shift = weight;
}

void LoadGlossySample(uint index, uint2 p, HitPacket packet, inout RayDesc ray,
    out float3 weight, out float spread, out float confidence, out uint seed)
{
    PathState state = pathStates[index];
    ray.Direction = state.origin;
    seed = state.direction;
    spread = asfloat(state.weightCone.x);
    confidence = asfloat(state.weightCone.y);
    weight = packet.shift;
    if (packet.flags & PacketBent)
        weight = (frame&1u) ? rasterSpecHistoryB[p].rgb : rasterSpecHistoryA[p].rgb;
}

uint2 DispatchSize(uint count)
{
    uint groups = (count + 63u) >> 6u;
    return uint2(min(groups,DispatchRow),(groups+DispatchRow-1u)/DispatchRow);
}

// Only the wave or tile spanning a boundary touches two argument
// records. Job indices in the persistent lists remain global.
void GrowDispatch(RWStructuredBuffer<uint> args, uint base, uint stride, uint first, uint count, bool split)
{
    uint batch = 0u;
    if (split && count > splitOptions.w)
    {
        batch = (count-1u)/splitOptions.w;
        uint start = batch*splitOptions.w;
        count -= start;
        if (first < start)
        {
            uint2 full = DispatchSize(splitOptions.w);
            uint previous = base+(batch-1u)*stride;
            InterlockedMax(args[previous],full.x);
            InterlockedMax(args[previous+1u],full.y);
        }
    }
    uint2 size = DispatchSize(count);
    base += batch*stride;
    InterlockedMax(args[base],size.x);
    InterlockedMax(args[base+1u],size.y);
}

// The first lobe selects the output channel. Only the immediately
// preceding lobe determines how the next vertex is sampled.
void QueueSegment(uint index, uint k, uint steps, bool specular, bool previousGlossy, HitInfo h, RayDesc ray,
    float3 throughput, float width, float incomingSpread, uint seed, float confidence)
{
    bool glossy;
    float raySpread;
    GuideDraw unusedDraw;
    if (!SampleRasterRay(h,h.worldNormal,index,k,previousGlossy,seed,throughput,ray,glossy,raySpread,confidence,unusedDraw)) return;
    if (!all(isfinite(throughput)) || any(throughput>65504.0))
    {
        SamplingEvent(PtEndPacking);
        return;
    }
    PathState state;
    state.origin = ray.Origin;
    uint2 oct = uint2(round(saturate(PackOctNormal(ray.Direction)*0.5+0.5)*65535.0));
    state.direction = oct.x | (oct.y<<16u);
    // All four half values are non-negative. Carry path confidence in
    // their sign bits without growing the continuation queue.
    uint c = uint(round(saturate(confidence)*15.0));
    state.weightCone = uint2(RasterHalf(throughput.rg),RasterHalf(float2(throughput.b,width))) & 0x7fff7fffu;
    state.weightCone |= uint2(((c&1u)<<15u)|((c&2u)<<30u),((c&4u)<<13u)|((c&8u)<<28u));
    pathStates[index] = state;
    // The current moment ZW channels are free until AccumulateRaster.
    // Carry the actual sampling normal for the cosine/NEE balance heuristic.
    if (!glossy && (((flags & FlagEmissive) && (flags & FlagHasEmissive)) ||
        CameraStudyEnabled(StudyDiffuseTail)))
    {
        uint2 pixel = uint2(index%renderSize.x,index/renderSize.x);
        float2 packedNormal = PackOctNormal(h.worldNormal);
        // Only a glossy first segment can carry virtual motion in XY.
        float2 motion = 0.0;
        uint tag = TailReceiver(h,k,previousGlossy,index);
        if (tag) motion = float2(1u+((tag-1u)&1023u),(tag-1u)>>10u);
        else if (specular) motion = (frame&1u) ? momentsB[pixel].xy : momentsA[pixel].xy;
        if (frame&1u) momentsB[pixel] = float4(motion,packedNormal);
        else momentsA[pixel] = float4(motion,packedNormal);
    }
    // The host limits wavefront capacity to 2^24 pixels. The remaining
    // byte carries the two lobe bits, depth and quantized angular spread.
    raySpread = max(incomingSpread,raySpread);
    uint spread = uint(round(saturate((raySpread-PixelCone())/0.08)*31.0));
    uint job = index | (spread<<24u) | (steps == 3u ? 1u<<29u : 0u) |
        (glossy ? 1u<<30u : 0u) | (specular ? 1u<<31u : 0u);
    uint lanes = WaveActiveCountBits(true);
    uint offset = 0u;
    if (WaveIsFirstLane())
    {
        InterlockedAdd(rasterCounts[k == 1u ? 29u : 33u],lanes,offset);
        if (k == 1u) GrowDispatch(secondArgs,0u,3u,offset,offset+lanes,(splitOptions.x&2u)!=0u);
        else GrowDispatch(thirdArgs,0u,3u,offset,offset+lanes,false);
    }
    // Stable partition by lobe, material and four direction regions. Each
    // byte holds up to 128 lanes, including waves that all take one path.
    bool smoothMaterial = h.metallic > 0.5 || h.roughness < 0.3 || h.coatCode != 0u;
    float lateral = abs(ray.Direction.x) > abs(ray.Direction.y) ? ray.Direction.x : ray.Direction.y;
    uint bucket = (lateral >= 0.0 ? 2u : 0u) | (ray.Direction.z >= 0.0 ? 1u : 0u);
    uint category = (glossy ? 2u : 0u) | (smoothMaterial ? 1u : 0u);
    if (CameraStudyEnabled(StudySkipDirection)) bucket = 0u;
    if (CameraStudyEnabled(StudySkipMaterial)) category &= 2u;
    if (CameraStudyEnabled(StudySkipLobe)) category &= 1u;
    if (CameraStudyEnabled(StudySkipDirection) && CameraStudyEnabled(StudySkipMaterial) &&
        CameraStudyEnabled(StudySkipLobe))
    {
        offset = WaveReadLaneFirst(offset)+WavePrefixCountBits(true);
        if (k == 1u) continuations[offset] = job;
        else rasterEndpoints[offset] = job;
        return;
    }
    uint unit = 1u << (8u*bucket);
    uint4 bins = 0u;
    bins[category] = unit;
    uint4 counts = WaveActiveSum(bins);
    uint4 prefix = WavePrefixSum(bins);
    // Multiplication sums the lower bytes into the high byte without carries.
    uint earlier = counts[category] & (unit-1u);
    if (category >= 1u) earlier += counts.x;
    if (category >= 2u) earlier += counts.y;
    if (category >= 3u) earlier += counts.z;
    uint base = (earlier*0x01010101u)>>24u;
    uint rank = (prefix[category]>>(8u*bucket))&255u;
    offset = WaveReadLaneFirst(offset)+base+rank;
    if (k == 1u) continuations[offset] = job;
    else rasterEndpoints[offset] = job;
}

// A primary water pixel has no bounce. A secondary water hit ends the
// path, so the combined queue has at most one entry per render pixel.
void QueueWater(uint job)
{
    uint lanes = WaveActiveCountBits(true);
    uint offset = 0u;
    if (WaveIsFirstLane())
    {
        InterlockedAdd(rasterCounts[WaterJobCount],lanes,offset);
        uint2 size = DispatchSize(offset+lanes);
        InterlockedMax(waterArgs[0],size.x);
        InterlockedMax(waterArgs[1],size.y);
    }
    waterJobs[WaveReadLaneFirst(offset)+WavePrefixCountBits(true)] = job;
}

float BounceLimit()
{
    return max(6.0,RadiancePeak(skyHorizonColor)*2.5);
}

// A terminal hit can overwrite its own continuation slot. The history
// carries the limited air/emission contribution and first hit distance.
// Retain the scale to apply the radiance limit only after adding water.
void QueueWaterEndpoint(uint2 p, bool specular, RayDesc ray, float3 weight, float3 sum)
{
    if (!all(isfinite(weight)) || !all(isfinite(sum)) || !any(weight > 0.0)) return;
    uint index = p.y*renderSize.x+p.x;
    PathState state;
    state.origin = ray.Origin + ray.Direction*ray.TMax;
    uint2 oct = uint2(round(saturate(PackOctNormal(ray.Direction)*0.5+0.5)*65535.0));
    state.direction = oct.x | (oct.y<<16u);
    float scale = max(1.0,RadiancePeak(sum)/BounceLimit());
    state.weightCone = uint2(RasterHalf(min(weight.rg,65504.0)),RasterHalf(min(float2(weight.b,scale),65504.0)));
    pathStates[index] = state;
    QueueWater(index | (specular ? SpecularWaterJob : 0u));
}

// Share the material query and lighting code for both water paths.
