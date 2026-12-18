// Shared by the caster passes and receiver lookups. Keep the packed
// layout in sync with SunCache::Address and LampShadowCache::Address.
static const uint MovingLampStart = 64u;
static const uint MovingFaceStart = 2u+6u*MovingLampStart;

// Match LampShadowCache::Address. XY is the tile origin, Z the face size.
uint3 LampAddress(uint tile)
{
    uint index = tile-2u;
    uint start = index<48u ? 0u : (index<192u ? 48u : (index<384u ? 192u : 384u));
    uint top = start==0u ? 4096u : (start==48u ? 5120u : (start==192u ? 5888u : 6144u));
    uint side = start==48u ? 128u : (start==192u ? 64u : 256u);
    uint offset = (index-start)*side;
    return uint3(offset%3072u,top+(offset/3072u)*side,side);
}
static const float LampNear = 0.35;

float SunExtent(uint level)
{
    return level == 0u ? 14.0 : (level == 1u ? 44.0 : (level == 2u ? 110.0 : (level == 3u ? 275.0 : 660.0)));
}

uint3 SunAddress(uint layer)
{
    static const uint3 layout[10] = {
        uint3(0,0,2048),uint3(2048,0,2048),uint3(0,2048,1536),uint3(3072,2048,1024),uint3(0,3584,512),
        uint3(1536,2048,1536),uint3(3072,3072,1024),uint3(3072,4096,768),uint3(3072,4864,512),uint3(3072,5376,256)
    };
    return layout[layer];
}

float4 SunProject(uint level,float3 world,float4 right,float4 up,float4 axis)
{
    float2 xy = float2(dot(world,right.xyz)-right.w,dot(world,up.xyz)-up.w);
    return float4(xy/SunExtent(level),0.5-(dot(world,axis.xyz)-axis.w)/2048.0,1.0);
}

float4 LampProject(uint tile,float3 world,float4 lamp)
{
    uint face = (tile-2u)%6u;
    float3 d = world-lamp.xyz;
    float3 v = face < 2u ? d.yzx : (face < 4u ? d.zxy : d.xyz);
    float w = (face & 1u) ? -v.z : v.z;
    // Clip at this emitter's actual influence radius in all six views.
    return float4(v.xy,(w-LampNear)/(1.0-LampNear*lamp.w),w);
}
