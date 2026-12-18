#include "dxrinstance.hlsli"
#include "dxrflags.hlsli"

// Constants prefix shared with dxrreflections.hlsl.
cbuffer Camera : register(b0)
{
    row_major float4x4 inverseView;
    float4 eye;
    row_major float4x4 viewProjection;
    row_major float4x4 previous;
    uint2 size;
    uint frame, parity;
    float2 jitter, previousJitter;
    float4 skyLighting[5];
    float wetness, nearClip, farClip;
    uint flags;
    uint lightCount;
    float storefrontRange, nightEmission, glassRoughness;
};
cbuffer Draw : register(b1) { uint instance, properties; };
cbuffer CullPhase : register(b2) { uint phase; float3 shadowLamp; float shadowInvRadius;
    float3 shadowPadding;
    float4 shadowRight,shadowUp,shadowAxis;
};
ByteAddressBuffer metadata : register(t0);
ByteAddressBuffer vertices : register(t1);
ByteAddressBuffer indices : register(t2);
struct Packet
{
    uint id, properties;
    uint2 vb, ib;
    uint count, reserved;
    float3 low, high;
};
StructuredBuffer<Packet> packets : register(t3);
RWByteAddressBuffer commands : register(u0);
RWByteAddressBuffer levels : register(u1);
Texture2D<uint4> coverage : register(t4);

// Positive linear depth. Each 32x32 block owns sixteen 8x8 maxima and a
// parent maximum. Empty samples make the corresponding cell non-occluding.
uint BlockBase(uint2 block)
{
    return 68u*(block.y*((size.x+31u)/32u)+block.x);
}

groupshared uint farthest[16];

[numthreads(16,16,1)]
void BuildRasterHiZ(uint3 block : SV_GroupID, uint3 lane : SV_GroupThreadID, uint i : SV_GroupIndex)
{
    if (i < 16u) farthest[i] = 0u;
    GroupMemoryBarrierWithGroupSync();
    uint2 base = block.xy*32u+lane.xy*2u;
    float z = 0.0;
    [unroll] for (uint y=0u; y<2u; ++y)
    [unroll] for (uint x=0u; x<2u; ++x)
    {
        uint2 pixel = min(base+uint2(x,y),size-1u);
        float d = asfloat(coverage[pixel].w);
        z = max(z,d > 0.0 ? d : 3.4e38);
    }
    uint at = BlockBase(block.xy);
    InterlockedMax(farthest[(lane.y>>2u)*4u+(lane.x>>2u)],asuint(z));
    GroupMemoryBarrierWithGroupSync();
    if (i < 16u) levels.Store(at+4u*i,farthest[i]);
    if (!i)
    {
        uint parent = farthest[0];
        [unroll] for (uint k=1; k<16u; ++k) parent = max(parent,farthest[k]);
        levels.Store(at+64u,parent);
    }
}

bool Hidden(float2 low, float2 high, float depth)
{
    uint2 a = uint2(clamp(floor(low)-1.0,0.0,float2(size-1u)));
    uint2 b = uint2(clamp(ceil(high)+1.0,0.0,float2(size-1u)));
    bool coarse = any(b-a > 32u);
    uint shift = coarse ? 5u : 3u;
    a >>= shift;
    b >>= shift;
    bool oversized = any(b-a > 5u);
    if (properties)
    {
        commands.InterlockedAdd(properties+4u*(ProfileGroupWords+HiZCandidatesIndex),1u);
        if (oversized) commands.InterlockedAdd(properties+4u*(ProfileGroupWords+HiZOversizeIndex),1u);
    }
    if (oversized) return false;
    float limit = depth-max(0.08,depth*0.002);
    [loop] for (uint y=a.y; y<=b.y; ++y)
    [loop] for (uint x=a.x; x<=b.x; ++x)
    {
        uint2 cell = uint2(x,y);
        uint addr = coarse ? BlockBase(cell)+64u : BlockBase(cell>>2u)+4u*((y&3u)*4u+(x&3u));
        if (asfloat(levels.Load(addr)) >= limit) return false;
    }
    return true;
}

float3x4 Transform(uint id)
{
    uint at = id * MetaStride + MetaCurrent;
    return float3x4(asfloat(metadata.Load4(at)),asfloat(metadata.Load4(at+16u)),asfloat(metadata.Load4(at+32u)));
}

float4 Project(float3 world)
{
    float4 projected = mul(viewProjection,float4(world-eye.xyz,0));
    projected.xy += jitter * float2(2,-2) / float2(size) * projected.w;
    // Reverse Z for precision close to the camera and far from it.
    projected.z = nearClip * (farClip-projected.w) / (farClip-nearClip);
    return projected;
}

uint OutsidePlanes(float4 c)
{
    return (c.x < -c.w ? 1u : 0u) | (c.x > c.w ? 2u : 0u) |
           (c.y < -c.w ? 4u : 0u) | (c.y > c.w ? 8u : 0u) |
           (c.z < 0 ? 16u : 0u) | (c.z > c.w ? 32u : 0u);
}

void EmitDraw(Packet p, bool second)
{
    uint slot;
    commands.InterlockedAdd(second ? 40u : 0u,1u,slot);
    uint address = 64u+RasterDrawBytes*(slot+(second ? instance : 0u));
    // Match CreateRasterVisibility. The input Packet keeps its upload layout.
    commands.Store4(address,uint4(p.vb,p.ib));
    commands.Store2(address+16u,uint2(p.id,p.properties));
    commands.Store4(address+24u,uint4(p.count,1u,0u,0u));
}

// A cover may produce many packets. Collect independent bits so a
// single visible child keeps the entire placement eligible next frame.
void ReportPlacement(Packet p,uint bin)
{
    if (!p.reserved) return;
    uint bit=p.reserved-1u;
    uint word=655376u+1u+4u*512u+bin*512u+(bit>>5u);
    commands.InterlockedOr(word*4u,1u<<(bit&31u));
}

float GroundCoverGust()
{
    return lerp(0.035, 0.11, saturate(wetness));
}

[numthreads(64,1,1)]
void CullScene(uint tid : SV_DispatchThreadID)
{
    if (tid >= instance) return;
    Packet p = packets[tid];
    // b1.y is a byte offset for CullScene only. Each packet enters once
    // in the first dispatch, then retires in exactly one of the phases.
    uint row = 0u;
    if (properties)
    {
        uint kind = (metadata.Load(p.id*MetaStride+MetaAlbedoAndFlags)>>24u)&15u;
        uint groupId = kind ? firstbithigh(kind) : 4u;
        row = properties+20u*groupId;
        if (phase != 2u) commands.InterlockedAdd(row,1u);
    }
    bool occluder = false;
    if (!(p.properties & 1u))
    {
        float3x4 transform = Transform(p.id);
        float3 boxMin = p.low, boxMax = p.high;
        if (metadata.Load(p.id * MetaStride + MetaExtraFlags) & 65536u)
        {
            // RasterVS bends in world XY, even for rotated and scaled instances.
            float3 center = mul(transform,float4((p.low+p.high)*0.5,1.0));
            float3 radius = mul(abs((float3x3)transform),abs(p.high-p.low)*0.5);
            radius.xy += GroundCoverGust();
            boxMin = center-radius;
            boxMax = center+radius;
            transform = float3x4(1,0,0,0, 0,1,0,0, 0,0,1,0);
        }
        uint outside = 63u;
        float2 low = 1e20, high = -1e20;
        float depth = 1e20;
        [unroll] for (uint j=0; j<8; ++j)
        {
            float3 xyz = lerp(boxMin,boxMax,float3(j & 1u,(j>>1u)&1u,j>>2u));
            float4 c = Project(mul(transform,float4(xyz,1)));
            float2 pixel = (c.xy/max(c.w,nearClip)*float2(0.5,-0.5)+0.5)*float2(size);
            low = min(low,pixel);
            high = max(high,pixel);
            depth = min(depth,c.w);
            outside &= OutsidePlanes(c);
        }
        if (outside)
        {
            if (phase != 2u) ReportPlacement(p,2u);
            if (row && phase != 2u) commands.InterlockedAdd(row+4u,1u);
            return;
        }
        // Only large, static, fully opaque bounds can seed the hierarchy.
        occluder = phase != 0u && !(p.properties & 7u) && all(high-low >= 96.0);
        [branch] if (phase == 2u && !occluder && depth > nearClip)
        {
            if (Hidden(low,high,depth))
            {
                ReportPlacement(p,1u);
                commands.InterlockedAdd(44u,1u);
                if (row) commands.InterlockedAdd(row+8u,1u);
                return;
            }
        }
    }
    if ((phase == 1u) != occluder) return;
    if (row)
    {
        commands.InterlockedAdd(row+12u,1u);
        commands.InterlockedAdd(row+16u,p.count/3u);
    }
    ReportPlacement(p,0u);
    EmitDraw(p,phase == 2u);
}

struct Vertex
{
    float4 position : SV_Position;
    float2 bary : TEXCOORD0;
    nointerpolation uint key : TEXCOORD1;
    float viewDepth : TEXCOORD2;
};

Vertex RasterVS(uint id : SV_VertexID)
{
    Vertex result;
    float3 local = asfloat(vertices.Load3(indices.Load(4u*id)*12u));
    float3 world = mul(Transform(instance),float4(local,1));
    uint extraFlags = metadata.Load(instance * MetaStride + MetaExtraFlags);
    if (extraFlags & 65536u)
    {
        float t = float(frame) * 0.032;
        float bend = saturate(local.z * 2.2) * GroundCoverGust();
        float phase = world.x * 0.37 + world.y * 0.29 + t;
        world.xy += float2(sin(phase), cos(phase * 0.83 + 1.1)) * bend;
    }
    result.position = Project(world);
    // Interpolate clip W with perspective correction. Both Hi-Z and the
    // material resolve need linear view depth, independent of reverse Z.
    result.viewDepth = result.position.w;
    result.bary = float2(id%3u == 1u ? 1 : 0,id%3u == 2u ? 1 : 0);
    result.key = (instance+1u) | (properties << 16u);
    return result;
}

uint4 RasterPS(Vertex v, uint primitiveId : SV_PrimitiveID, bool front : SV_IsFrontFace) : SV_Target
{
    uint2 bary = uint2(round(saturate(v.bary)*65535.0));
    return uint4(v.key | (front ? 0x80000000u : 0u),primitiveId,bary.x | (bary.y<<16u),asuint(v.viewDepth));
}

struct FarOut
{
    float4 position : SV_Position;
    float3 worldPos : TEXCOORD0;
    float3 worldNormal : TEXCOORD1;
    float3 albedo : TEXCOORD2;
    float viewDist : TEXCOORD3;
};

float3 UnpackFarNormal10(uint p)
{
    int3 s = int3(int(p << 22) >> 22, int(p << 12) >> 22, int(p << 2) >> 22);
    float3 n = float3(s) * (1.0 / 511.0);
    float len = length(n);
    return len > 1e-4 ? n / len : float3(0, 0, 1);
}

FarOut FarHorizonVS(uint id : SV_VertexID)
{
    FarOut o;
    uint vi = indices.Load(4u * id);
    uint off = vi * 20u;
    float3 world = asfloat(vertices.Load3(off));
    uint col = vertices.Load(off + 12u);
    uint pn = vertices.Load(off + 16u);
    float3 rel = world - eye.xyz;
    float4 proj = mul(viewProjection, float4(rel, 0.0));
    proj.xy += jitter * float2(2.0, -2.0) / float2(size) * proj.w;
    float farLimit = max(farClip, 4500.0);
    proj.z = nearClip * (farLimit - proj.w) / (farLimit - nearClip);
    o.position = proj;
    o.worldPos = world;
    o.worldNormal = UnpackFarNormal10(pn);
    float3 srgb = float3(col & 255u, (col >> 8u) & 255u, (col >> 16u) & 255u) * (1.0 / 255.0);
    o.albedo = srgb * srgb;
    o.viewDist = length(rel);
    return o;
}

float4 FarHorizonPS(FarOut i) : SV_Target
{
    float3 n = normalize(i.worldNormal);
    float3 sunDir = skyLighting[0].xyz;
    float sunInt = skyLighting[0].w;
    float3 sunCol = skyLighting[1].xyz;
    float ambScale = skyLighting[1].w;
    float3 amb = skyLighting[4].xyz * ambScale;
    float nl = saturate(dot(n, sunDir));
    float hemi = lerp(0.55, 1.0, saturate(n.z * 0.5 + 0.5));
    float3 lit = i.albedo * (amb * hemi + sunCol * sunInt * nl * 0.85);
    // Subtle procedural lit skyscraper windows at night on vertical distant facades.
    if (nightEmission > 0.15 && abs(n.z) < 0.45)
    {
        float across = abs(n.x) > abs(n.y) ? i.worldPos.y : i.worldPos.x;
        float2 cell = floor(float2(across, i.worldPos.z) * float2(0.18, 0.24));
        float h = frac(sin(dot(cell, float2(127.1, 311.7))) * 43758.5453);
        if (h > 0.72)
            lit += float3(1.0, 0.82, 0.55) * (0.45 * nightEmission * (h - 0.72) * 3.5);
    }
    // Keep actual depth for camera fog and foreground effect occlusion.
    return float4(max(lit, 0.0), clamp(i.viewDist, 1.0, 65504.0));
}

#include "dxrshadowprojection.hlsli"

float4 CasterClip(float3 world)
{
    if (phase>=512u) return SunProject((phase-512u)%SunLevels,world,shadowRight,shadowUp,shadowAxis);
    return LampProject(phase,world,float4(shadowLamp,shadowInvRadius));
}

// Camera Hi-Z cannot reject an off-screen caster. Use light-space bounds,
// including the original posed streams when their bind bounds are unsafe.
[numthreads(64,1,1)]
void CullCasters(uint tid : SV_DispatchThreadID)
{
    if (tid >= instance) return;
    Packet p = packets[tid];
    bool solar = phase>=512u;
    bool moving = solar ? phase>=512u+SunLevels : phase>=MovingFaceStart;
    if (moving != ((p.properties&2u)!=0u)) return;
    if (!(p.properties & 1u))
    {
        float3x4 transform = Transform(p.id);
        // Respect streamed LOD selection. Ignore subtexel static bounds only
        // in distant cascades, never posed characters or moving vehicles.
        [branch] if (solar && !moving && phase>=514u)
        {
            float texel = 2.0*SunExtent(phase-512u)/float(SunAddress(phase-512u).z);
            float3 diameter = mul(abs((float3x3)transform),abs(p.high-p.low));
            if (dot(diameter,diameter)<0.36*texel*texel) return;
        }
        // Reject distant casters before projecting eight corners for each
        // cube face. The absolute linear transform also covers shear and
        // nonuniform scale. Keep the full face test for the surviving box.
        [branch] if (phase >= 2u && shadowInvRadius > 0.0)
        {
            float3 center = mul(transform,float4((p.low+p.high)*0.5,1.0));
            float3 radius = mul(abs((float3x3)transform),abs(p.high-p.low)*0.5);
            float3 nearest = max(abs(center-shadowLamp)-radius-0.05,0.0);
            if (any(nearest*shadowInvRadius > 1.0)) return;
        }
        uint outside = 63u;
        [unroll] for (uint j=0; j<8; ++j)
        {
            float3 xyz = lerp(p.low,p.high,float3(j & 1u,(j>>1u)&1u,j>>2u));
            float4 c = CasterClip(mul(transform,float4(xyz,1)));
            outside &= OutsidePlanes(c);
        }
        if (outside) return;
    }
    EmitDraw(p,false);
}

float4 CasterVS(uint id : SV_VertexID) : SV_Position
{
    float3 local = asfloat(vertices.Load3(indices.Load(4u*id)*12u));
    return CasterClip(mul(Transform(instance),float4(local,1)));
}

// A negative tag requests alpha-aware ray traversal at the receiver.
// This prevents fences, foliage and LOD fades from becoming solid cards.
float CasterPS(float4 position : SV_Position) : SV_Target
{
    return (properties & 4u) ? -1.0-position.z : position.z;
}
