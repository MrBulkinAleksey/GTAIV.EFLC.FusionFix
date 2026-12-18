// The first two tiles are nested, texel-stabilised orthographic views.
// Static cubes and moving overlays occupy the lower rows. The face bases,
// clipping convention and atlas addresses are shared by draw and lookup.
static const uint SunTile = 1536u;
static const uint MovingLampStart = 64u;
static const uint MovingFaceStart = 2u+6u*MovingLampStart;

// Match LampShadowCache::Address. XY is the tile origin, Z the face size.
uint3 LampAddress(uint tile)
{
    uint index = tile-2u;
    uint start = index<48u ? 0u : (index<192u ? 48u : (index<384u ? 192u : 384u));
    uint top = start==0u ? 1536u : (start==48u ? 2560u : (start==192u ? 3328u : 3584u));
    uint side = start==48u ? 128u : (start==192u ? 64u : 256u);
    uint offset = (index-start)*side;
    return uint3(offset%3072u,top+(offset/3072u)*side,side);
}
static const float LampNear = 0.35;

float SunExtent(uint tile)
{
    return tile == 0u ? 24.0 : 96.0;
}

float4 ShadowProject(uint tile, float3 world, float3 eyePos, float3 sun, float4 lamp)
{
    if (tile < 2u)
    {
        float3 axis = abs(sun.z) < 0.98 ? float3(0,0,1) : float3(1,0,0);
        float3 right = normalize(cross(axis,sun));
        float3 up = cross(sun,right);
        float radius = SunExtent(tile);
        float2 center = float2(dot(eyePos,right),dot(eyePos,up));
        float stepSize = (2.0*radius)/float(SunTile);
        center = round(center/stepSize)*stepSize;
        float2 xy = float2(dot(world,right),dot(world,up))-center;
        return float4(xy/radius,0.5-dot(world-eyePos,sun)/512.0,1.0);
    }
    uint face = (tile-2u)%6u;
    float3 d = world-lamp.xyz;
    float3 v = face < 2u ? d.yzx : (face < 4u ? d.zxy : d.xyz);
    float w = (face & 1u) ? -v.z : v.z;
    // Clip at this emitter's actual influence radius in all six views.
    return float4(v.xy,(w-LampNear)/(1.0-LampNear*lamp.w),w);
}
