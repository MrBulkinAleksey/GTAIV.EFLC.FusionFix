// The direct queue retires each producer/consumer pair before reusing
// this buffer. A packet holds either a SIGMA job or an exact surface hit.
// First rays without pane bending use shift for RGB throughput.
// No FP16 round-trip for barycentrics, pane shifts or local coordinates.
struct HitPacket
{
    uint record, flags, primitiveId;
    float distanceHit;
    float2 bary;
    float3 local, shift;
};
RWStructuredBuffer<HitPacket> splitHits : register(u75);
RWStructuredBuffer<uint> solarArgs : register(u76);
static const uint SolarJobs = 42u;
static const uint PacketFound = 1u<<24u, PacketWater = 1u<<25u;
static const uint PacketFront = 1u<<26u, PacketMoving = 1u<<27u;
static const uint PacketSkip = 1u<<28u;
static const uint PacketBent = 1u<<29u;
static const uint PacketLongRange = 1u<<30u;

HitPacket PackSolar(uint index, uint flags, uint blocker, float3 origin, float3 direction, float minT)
{
    HitPacket packet = (HitPacket)0;
    packet.record = index;
    packet.flags = flags;
    packet.primitiveId = blocker;
    packet.local = origin;
    packet.shift = direction;
    packet.distanceHit = minT;
    return packet;
}

HitPacket PackSurface(uint record, SurfaceHit surface, bool found, bool water, float limit)
{
    HitPacket packed;
    packed.record = record;
    packed.flags = surface.instanceId | (found ? PacketFound : 0u) | (water ? PacketWater : 0u) |
        (surface.front ? PacketFront : 0u) | (surface.moving ? PacketMoving : 0u);
    packed.primitiveId = surface.primitiveId;
    packed.distanceHit = found ? surface.t : limit;
    packed.bary = surface.bary;
    packed.local = surface.local;
    packed.shift = surface.shift;
    return packed;
}

SurfaceHit UnpackSurface(HitPacket packed)
{
    SurfaceHit surface = (SurfaceHit)0;
    surface.instanceId = packed.flags&0xffffffu;
    surface.primitiveId = packed.primitiveId;
    surface.bary = packed.bary;
    surface.t = packed.distanceHit;
    surface.local = packed.local;
    surface.shift = packed.shift;
    surface.front = (packed.flags & PacketFront)!=0u;
    surface.moving = (packed.flags & PacketMoving)!=0u;
    return surface;
}

// Two cursors in retired draw arguments per producer. Surface batches
// grow from the front and misses from the back of the exact job range.
// Only the boundary wave in the consumer needs both lighting paths.
static const uint SecondBins = 43u, FilmBins = 45u;
static const uint FirstDiffuseBins = 47u, FirstGlossyBins = 49u;
// Nine retired draw words per batch. The direct and indirect passes
// use disjoint cursors while sharing the same bounded packet storage.
static const uint HitCounters = 9u;

uint BatchCount(uint total)
{
    uint first = dispatchIndex*splitOptions.w;
    return min(total-min(first,total),splitOptions.w);
}

void PublishHit(uint bins, uint total, HitPacket packed)
{
    bins += dispatchIndex*HitCounters;
    uint kind = 0u;
    if (packed.flags & PacketFound)
    {
        uint address = (packed.flags&0xffffffu)*MetaStride;
        uint family = instanceMeta.Load(address+MetaExtraFlags);
        bool moving = instanceMeta.Load(address+MetaHistoryOwner)!=0u;
        kind = moving ? 3u : ((family & (1u|512u|2048u|4096u|16384u)) ? 2u : 1u);
    }

    // One byte per material class holds up to 128 lanes. The first byte
    // covers all misses, including water and rejected coating rays.
    uint unit = 1u<<(kind*8u);
    uint counts = WaveActiveSum(unit);
    uint misses = counts&255u;
    uint hits = WaveActiveCountBits(true)-misses;
    uint front = 0u, back = 0u;
    if (WaveIsFirstLane())
    {
        if (hits) InterlockedAdd(rasterCounts[bins],hits,front);
        if (misses) InterlockedAdd(rasterCounts[bins+1u],misses,back);
    }
    front = WaveReadLaneFirst(front);
    back = WaveReadLaneFirst(back);
    uint before = ((counts&(unit-1u))*0x01010101u)>>24u;
    uint rank = (WavePrefixSum(unit)>>(kind*8u))&255u;
    uint job = kind ? front+(before-misses)+rank : total-back-misses+rank;
    splitHits[job] = packed;
}
