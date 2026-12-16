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
};
cbuffer Draw : register(b1) { uint instance, properties, phase; };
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
    if (any(b-a > 5u)) return false;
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
    uint at = id * 160u + 112u;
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

[numthreads(64,1,1)]
void CullScene(uint tid : SV_DispatchThreadID)
{
    if (tid >= instance) return;
    Packet p = packets[tid];
    bool occluder = false;
    if (!(p.properties & 1u))
    {
        float3x4 transform = Transform(p.id);
        uint outside = 63u;
        float2 low = 1e20, high = -1e20;
        float depth = 1e20;
        [unroll] for (uint j=0; j<8; ++j)
        {
            float3 xyz = lerp(p.low,p.high,float3(j & 1u,(j>>1u)&1u,j>>2u));
            float4 c = Project(mul(transform,float4(xyz,1)));
            float2 pixel = (c.xy/max(c.w,nearClip)*float2(0.5,-0.5)+0.5)*float2(size);
            low = min(low,pixel);
            high = max(high,pixel);
            depth = min(depth,c.w);
            outside &= (c.x < -c.w ? 1u : 0u) | (c.x > c.w ? 2u : 0u) |
                       (c.y < -c.w ? 4u : 0u) | (c.y > c.w ? 8u : 0u) |
                       (c.z < 0 ? 16u : 0u) | (c.z > c.w ? 32u : 0u);
        }
        if (outside) return;
        // Only large, static, fully opaque bounds can seed the hierarchy.
        occluder = phase != 0u && !(p.properties & 7u) && all(high-low >= 96.0);
        [branch] if (phase == 2u && !occluder && depth > nearClip)
        {
            if (Hidden(low,high,depth))
            {
                commands.InterlockedAdd(44u,1u);
                return;
            }
        }
    }
    if ((phase == 1u) != occluder) return;
    uint slot;
    commands.InterlockedAdd(phase == 2u ? 40u : 0u,1u,slot);
    uint address = 64u + 40u*(slot+(phase == 2u ? instance : 0u));
    commands.Store2(address,uint2(p.id,p.properties));
    commands.Store4(address+8u,uint4(p.vb,p.ib));
    commands.Store4(address+24u,uint4(p.count,1u,0u,0u));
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
    uint extraFlags = metadata.Load(instance * 160u + 92u);
    if (extraFlags & (1024u | 65536u))
    {
        float t = float(frame) * 0.032;
        float gust = lerp(0.035, 0.11, saturate(wetness));
        float bend = (extraFlags & 65536u) ? (saturate(local.z * 2.2) * gust)
                                           : (saturate((local.z - 0.8) * 0.25) * gust * 1.4);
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
