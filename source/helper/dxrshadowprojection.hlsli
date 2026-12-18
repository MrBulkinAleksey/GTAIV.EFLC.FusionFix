#include "dxrshadowlayout.hlsli"

static const float LampNear = 0.35;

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
