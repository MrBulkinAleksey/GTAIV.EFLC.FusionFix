#include "dxrshadowprojection.hlsli"

Texture2D<float> shadowAtlas : register(t34);

// Negative means that a ray is required. Never mix depths across cascade
// borders, cube seams, or alpha-tested geometry with an unknown silhouette.
float ReadShadowTile(uint tile, float4 clip, float bias, float limit)
{
    bool sun = tile < 2u;
    if (clip.w <= 0.0 || clip.z < 0.0 || clip.z >= clip.w) return -1.0;
    float size = float(sun ? SunTile : LampTile);
    float2 pixel = (clip.xy/clip.w*float2(0.5,-0.5)+0.5)*size-0.5;
    if (any(pixel < 0.0) || any(pixel >= size-1.0)) return -1.0;
    uint2 base = uint2(pixel)+(sun ? uint2(tile*SunTile,0) : uint2((tile-2u)*LampTile,SunTile));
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
    if (!(hybridInfo.x & 1u)) return -1.0;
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

float HybridLamp(uint id, float3 pos, float3 face)
{
    if (!(hybridInfo.x & 1u) || id >= lightCount || all(hybridInfo.yz != id+1u)) return -1.0;
    float3 lamp = lights[id].position;
    float3 d = pos-lamp;
    float3 a = abs(d);
    uint axis = a.x >= max(a.y,a.z) ? 0u : (a.y >= a.z ? 1u : 2u);
    float w = a[axis];
    if (w < 0.7) return -1.0;
    uint faceId = axis*2u+(d[axis] < 0.0 ? 1u : 0u);
    uint tile = (hybridInfo.y == id+1u ? 2u : 8u)+faceId;
    float texel = 2.0*w/float(LampTile);
    float invRadius = lights[id].inverseRadius;
    float4 clip = ShadowProject(tile,pos+face*texel,0.0,0.0,float4(lamp,invRadius));
    return ReadShadowTile(tile,clip,0.5*texel*LampNear/((1.0-LampNear*invRadius)*w*w),0.0);
}
