#include "dxrshadowprojection.hlsli"

Texture2D<float> shadowAtlas : register(t34);

// Negative requests ray visibility. Reject cutout tags and tile seams
// before wrapping the logical texel into the static cache.
float MapDepth(uint3 rect, uint2 wrap, int2 texel)
{
    if (any(texel < 0) || any(texel >= int(rect.z))) return -1.0;
    uint2 at = uint2(texel)+wrap;
    at -= uint2(at >= rect.z)*rect.z;
    return shadowAtlas[rect.xy+at];
}

// Estimate a mean blocker plane, then project the emitter radius onto
// the receiver. Lamp depths must be linearised before averaging.
float ReadShadowTile(uint3 rect,uint2 wrap,float4 clip,float texel,float limit,
                     float sourceRadius,float invRange,bool solar)
{
    if (clip.w <= 0.0 || clip.z < 0.0 || clip.z >= clip.w) return -1.0;
    float2 pixel = (clip.xy/clip.w*float2(0.5,-0.5)+0.5)*float(rect.z)-0.5;
    int2 base = int2(floor(pixel));
    float z = clip.z/clip.w;
    float scale = 1.0-LampNear*invRange;
    float bias = 0.5*texel*(solar ? 1.0/2048.0 : LampNear/(scale*clip.w*clip.w));
    // A caster beyond ray reach can hide a nearer one in the same texel.
    // Ask DXR instead of reporting an unconditionally lit receiver.
    float reach = limit/2048.0;
    float4 lit = 0.0;
    float sum = 0.0, count = 0.0;
    float search = min(10.0,sourceRadius*(solar ? limit : 2.0)/texel);
    [loop] for (uint j=0u;j<8u;++j)
    {
        int2 delta = int2(j&1u,(j>>1u)&1u);
        if (j>=4u)
        {
            if (search<1.5) break;
            float2 dir = j<6u ? float2(0.94,0.34) : float2(-0.34,0.94);
            delta = int2(round(frac(pixel)+dir*((j&1u) ? -0.65 : 0.65)*search));
        }
        float d = MapDepth(rect,wrap,base+delta);
        if (d<0.0 || (solar && d<=z-reach)) return -1.0;
        bool blocked = (d < z-bias);
        if (j<4u) lit[j&3u] = blocked ? 0.0 : 1.0;
        if (blocked)
        {
            sum += solar ? (z-d)*2048.0 : LampNear/max(1e-6,1.0-d*scale);
            count += 1.0;
        }
    }
    float2 f = frac(pixel);
    float core = lerp(lerp(lit.x,lit.y,f.x),lerp(lit.z,lit.w,f.x),f.y);
    if (count==0.0 || count==8.0) return core;
    float blocker = sum/count;
    float expansion = solar ? blocker : (clip.w-blocker)/max(blocker,LampNear);
    float radius = min(10.0,sourceRadius*expansion/texel);
    if (radius<=0.75) return core;
    if (solar) SamplingEvent(16u);
    else SamplingEvent(17u);
    // Fixed disk in projection space avoids temporal shimmer on cached tiles.
    static const float2 disk[8] = {
        float2(0.25,0),float2(-0.32,0.29),float2(0.05,-0.56),float2(0.40,0.53),
        float2(-0.74,-0.13),float2(0.70,-0.45),float2(-0.23,0.87),float2(-0.45,-0.86)
    };
    float filtered = 0.0;
    [loop] for (uint k=0u;k<8u;++k)
    {
        float d = MapDepth(rect,wrap,int2(round(pixel+disk[k]*radius)));
        if (d<0.0 || (solar && d<=z-reach)) return -1.0;
        filtered += (d < z-bias) ? 0.0 : 0.125;
    }
    return lerp(core,filtered,saturate((radius-0.75)*0.8));
}

float SunLayerPair(uint level,float3 pos,float3 face,float limit)
{
    uint i = level*4u;
    float4 right = sunTransforms[i], up = sunTransforms[i+1u], axis = sunTransforms[i+2u];
    if (dot(axis.xyz,axis.xyz)<0.5 || abs(dot(pos,axis.xyz)-axis.w)+limit >= 1024.0) return -1.0;
    uint2 offset = asuint(sunTransforms[i+3u].xy);
    float visibility = 1.0;
    [loop] for (uint layer=0u;layer<2u;++layer)
    {
        uint3 rect = SunAddress(level+5u*layer);
        float texel = 2.0*SunExtent(level)/float(rect.z);
        float4 c = SunProject(level,pos+face*texel,right,up,axis);
        visibility = min(visibility,ReadShadowTile(rect,offset,c,texel,limit,SunTangent(),0.0,true));
        if (visibility<=0.0) break;
        offset = 0u;
    }
    return visibility;
}

float HybridSun(float3 pos, float3 face, float limit)
{
    if (!(hybridInfo.x & 1u) || sunIntensity<=0.0) return -1.0;
    float range = length(pos-EyePosition());
    if (range>=600.0) return -1.0;
    uint level = range<12.0 ? 0u : (range<40.0 ? 1u : (range<100.0 ? 2u : (range<250.0 ? 3u : 4u)));
    float end = level==0u ? 12.0 : (level==1u ? 40.0 : (level==2u ? 100.0 : 250.0));
    if (level==0u) SamplingEvent(10u);
    else if (level==1u) SamplingEvent(11u);
    else if (level==2u) SamplingEvent(12u);
    else if (level==3u) SamplingEvent(13u);
    else SamplingEvent(14u);
    float visibility = SunLayerPair(level,pos,face,limit);
    [branch] if (visibility>=0.0 && level<4u && range>0.92*end)
    {
        float farVis = SunLayerPair(level+1u,pos,face,limit);
        if (farVis<0.0) return -1.0;
        visibility = lerp(visibility,farVis,smoothstep(0.92*end,end,range));
    }
    return visibility;
}

uint LampBinding(uint id)
{
    if (!(hybridInfo.x & 1u) || id >= lightCount) return 0u;
    // The adapter retains the original pad field for windows, moving beams
    // and cinematic lights. Only stationary lamps have a helper binding.
    if (lights[id].flags & (LightFlagWindow | LightFlagVehicle | 64u)) return 0u;
    return uint(max(0.0,-lights[id].pad.x));
}

float LampLayer(uint tile, float3 pos, float3 face, float w, float4 lamp, float radius)
{
    float texel = 2.0*w/float(LampAddress(tile).z);
    float4 clip = LampProject(tile,pos+face*texel,lamp);
    return ReadShadowTile(LampAddress(tile),uint2(0,0),clip,texel,0.0,radius,lamp.w,false);
}

float HybridLamp(uint id, float3 pos, float3 face)
{
    uint binding = LampBinding(id);
    if (!binding) return -1.0;
    float3 lamp = lights[id].position;
    float3 d = pos-lamp;
    float3 a = abs(d);
    uint axis = a.x >= max(a.y,a.z) ? 0u : (a.y >= a.z ? 1u : 2u);
    float w = a[axis];
    if (w < 0.7) return -1.0;
    uint faceId = axis*2u+(d[axis] < 0.0 ? 1u : 0u);
    bool moving = (binding & (1u<<(11u+faceId))) != 0u;
    uint overlay = (binding>>7u)&15u;
    if (moving && !overlay) return -1.0;
    float4 source = float4(lamp,lights[id].inverseRadius);
    uint tile = 2u+6u*((binding&127u)-1u)+faceId;
    float visibility = LampLayer(tile,pos,face,w,source,LampRadius(lights[id]));
    [branch] if (moving && visibility >= 0.0)
    {
        uint dynamicTile = 2u+6u*(MovingLampStart+overlay-1u)+faceId;
        visibility = min(visibility,LampLayer(dynamicTile,pos,face,w,source,LampRadius(lights[id])));
    }
    return visibility;
}
