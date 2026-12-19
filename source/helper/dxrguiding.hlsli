// Optional replay allocation follows both world and film banks.
// Read the previous generation exclusively. Atomically claim this frame's
// record once, even if a cell covers many pixels or two keys collide.
uint StudyAddress(uint key, uint serial)
{
    return WorldCacheBytes/16u+(serial&1u)*StudyBankRecords+2u*(key&(StudySlots-1u));
}

struct GuideDraw
{
    uint key, sector;
    float ratio;
};

uint4 GuideHistory(uint address, uint key)
{
    uint4 header = worldBounce[address];
    return header.x == key && header.w == frame-1u ? header : 0u;
}

GuideDraw ChooseSector(HitInfo h, float3 position, uint index, inout float2 uv)
{
    GuideDraw result = (GuideDraw)0;
    [branch] if (!CameraStudyEnabled(StudyPathGuide) || !(giMode & RasterWorldCache)) return result;
    uint2 p = uint2(index%renderSize.x,index/renderSize.x);
    // ReSTIR GI reservoirs currently assume cosine proposals at their owners.
    if (!h.staticBuilding || !BroadDielectric(h) || !h.faceOct ||
        ((giMode & RasterGiMask) && RasterRepresentative(p))) return result;
    bool changing;
    uint revision = DiffuseRevision(position,changing);
    if (changing) return result;
    uint2 oct = uint2(saturate(PackOctNormal(h.worldNormal)*0.5+0.5)*63.0);
    uint plane = asuint(int(round(dot(position,RayFace(h))*32.0)));
    uint key = RadianceKey(int3(floor(position*2.0)),revision ^ Hash(plane) ^
        Hash(oct.x+64u*oct.y),h.worldNormal,h.frontFace);
    result.key = max(key,1u);
    result.sector = min(7u,uint(uv.x*8.0));
    result.ratio = 1.0;
    uint address = StudyAddress(result.key,frame-1u);
    uint4 header = GuideHistory(address,result.key);
    if (header.z < 8u) return result;

    uint4 packed = worldBounce[address+1u];
    float4 low = float4(UnpackHalf2(packed.x),UnpackHalf2(packed.y));
    float4 high = float4(UnpackHalf2(packed.z),UnpackHalf2(packed.w));
    float total = dot(low+high,float4(1,1,1,1));
    if (!(total > 0.0001)) return result;
    // Invert the CDF of the 50:50 mixture using the original azimuth
    // dimension. Leave the cosine elevation and all later dimensions intact.
    float u = uv.x*8.0;
    [unroll] for (uint j=0u;j<8u;++j)
    {
        float mass = j<4u ? low[j&3u] : high[j&3u];
        float ratio = SectorRatio(mass,total);
        if (u < ratio || j == 7u)
        {
            result.sector = j;
            result.ratio = ratio;
            uv.x = (float(j)+saturate(u/ratio))*0.125;
            break;
        }
        u -= ratio;
    }
    return result;
}

void TrainGuide(GuideDraw sampleInfo, float3 observed)
{
    SamplingEvent(GuideObserved);
    if (sampleInfo.ratio != 1.0) SamplingEvent(GuideSampled);
    if (!all(isfinite(observed))) return;
    uint key = sampleInfo.key;
    uint address = StudyAddress(key,frame);
    uint prior;
    InterlockedExchange(worldBounce[address].w,frame,prior);
    if (prior == frame) return;
    uint old = StudyAddress(key,frame-1u);
    uint4 header = GuideHistory(old,key);
    uint4 packed = header.x ? worldBounce[old+1u] : 0u;
    uint sector = sampleInfo.sector;
    uint shift = 4u*sector;
    uint count = (header.y>>shift)&15u;
    float2 pair = UnpackHalf2(packed[sector>>1u]);
    float value = clamp(RadiancePeak(observed),0.0,128.0);
    pair[sector&1u] = lerp(pair[sector&1u],value,1.0/float(1u+min(count,7u)));
    packed[sector>>1u] = RasterHalf(pair);
    uint counts = (header.y&~(15u<<shift)) | (min(count+1u,15u)<<shift);
    worldBounce[address+1u] = packed;
    worldBounce[address].xyz = uint3(key,counts,min(header.z+1u,255u));
    SamplingEvent(GuideTrained);
}
