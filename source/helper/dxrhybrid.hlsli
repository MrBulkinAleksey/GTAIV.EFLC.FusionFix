#include "dxrshadowprojection.hlsli"

Texture2D<float> shadowAtlas : register(t34);

// Negative means that a ray is required. Never mix depths across cascade
// borders, cube seams, or alpha-tested geometry with an unknown silhouette.
float ReadShadowTile(uint tile, float4 clip, float bias, float limit)
{
    bool sun = tile < 2u;
    if (clip.w <= 0.0 || clip.z < 0.0 || clip.z >= clip.w) return -1.0;
    uint3 rect = sun ? uint3(tile*SunTile,0u,SunTile) : LampAddress(tile);
    float size = float(rect.z);
    float2 pixel = (clip.xy/clip.w*float2(0.5,-0.5)+0.5)*size-0.5;
    if (any(pixel < 0.0) || any(pixel >= size-1.0)) return -1.0;
    uint2 base = uint2(pixel)+rect.xy;
    float4 depths = float4(shadowAtlas[base],shadowAtlas[base+uint2(1,0)],
                           shadowAtlas[base+uint2(0,1)],shadowAtlas[base+1u]);
    if (any(depths < 0.0)) return -1.0;
    float z = clip.z/clip.w;
    float4 visible = step(z-bias,depths);
    if (sun) visible = max(visible,step(depths,z-limit/512.0));
    float2 f = frac(pixel);
    return lerp(lerp(visible.x,visible.y,f.x),lerp(visible.z,visible.w,f.x),f.y);
}

float HybridSun(float3 pos, float3 face, float limit)
{
    if (parity != 21u || !(hybridInfo.x & 1u)) return -1.0;
    float3 eye = EyePosition();
    if (abs(dot(pos-eye,sunDirection))+limit >= 256.0) return -1.0;
    float4 nearClipPos = ShadowProject(0u,pos,eye,sunDirection,0.0);
    float edge = max(abs(nearClipPos.x),abs(nearClipPos.y));
    float visibility = -1.0;
    if (edge < 0.995)
    {
        float texel = 2.0*SunExtent(0u)/float(SunTile);
        float4 c = ShadowProject(0u,pos+face*texel,eye,sunDirection,0.0);
        visibility = ReadShadowTile(0u,c,0.5*texel/512.0,limit);
        if (visibility < 0.0 || edge <= 0.88) return visibility;
    }
    float texelFar = 2.0*SunExtent(1u)/float(SunTile);
    float4 farPos = ShadowProject(1u,pos+face*texelFar,eye,sunDirection,0.0);
    float farVis = ReadShadowTile(1u,farPos,0.5*texelFar/512.0,limit);
    if (visibility < 0.0 || farVis < 0.0) return farVis;
    return lerp(visibility,farVis,smoothstep(0.88,0.995,edge));
}

uint LampBinding(uint id)
{
    if (!(hybridInfo.x & 1u) || id >= lightCount) return 0u;
    // The adapter retains the original pad field for windows, moving beams
    // and cinematic lights. Only stationary lamps have a helper binding.
    if (lights[id].flags & (LightFlagWindow | LightFlagVehicle | 64u)) return 0u;
    return uint(max(0.0,-lights[id].pad.x));
}

float LampLayer(uint tile, float3 pos, float3 face, float w, float4 lamp)
{
    float texel = 2.0*w/float(LampAddress(tile).z);
    float4 clip = ShadowProject(tile,pos+face*texel,0.0,0.0,lamp);
    return ReadShadowTile(tile,clip,0.5*texel*LampNear/((1.0-LampNear*lamp.w)*w*w),0.0);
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
    float visibility = LampLayer(tile,pos,face,w,source);
    [branch] if (moving && visibility >= 0.0)
    {
        uint dynamicTile = 2u+6u*(MovingLampStart+overlay-1u)+faceId;
        visibility = min(visibility,LampLayer(dynamicTile,pos,face,w,source));
    }
    return visibility;
}
