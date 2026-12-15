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
cbuffer Draw : register(b1) { uint instance, properties; };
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
    if (!(p.properties & 1u))
    {
        float3x4 transform = Transform(p.id);
        uint outside = 63u;
        [unroll] for (uint j=0; j<8; ++j)
        {
            float3 xyz = lerp(p.low,p.high,float3(j & 1u,(j>>1u)&1u,j>>2u));
            float4 c = Project(mul(transform,float4(xyz,1)));
            outside &= (c.x < -c.w ? 1u : 0u) | (c.x > c.w ? 2u : 0u) |
                       (c.y < -c.w ? 4u : 0u) | (c.y > c.w ? 8u : 0u) |
                       (c.z < 0 ? 16u : 0u) | (c.z > c.w ? 32u : 0u);
        }
        if (outside) return;
    }
    uint slot;
    commands.InterlockedAdd(0,1u,slot);
    uint address = 64u + 40u*slot;
    commands.Store2(address,uint2(p.id,p.properties));
    commands.Store4(address+8u,uint4(p.vb,p.ib));
    commands.Store4(address+24u,uint4(p.count,1u,0u,0u));
}

struct Vertex
{
    float4 position : SV_Position;
    float2 bary : TEXCOORD0;
    nointerpolation uint key : TEXCOORD1;
};

Vertex RasterVS(uint id : SV_VertexID)
{
    Vertex result;
    float3 local = asfloat(vertices.Load3(indices.Load(4u*id)*12u));
    result.position = Project(mul(Transform(instance),float4(local,1)));
    result.bary = float2(id%3u == 1u ? 1 : 0,id%3u == 2u ? 1 : 0);
    result.key = (instance+1u) | (properties << 16u);
    return result;
}

uint4 RasterPS(Vertex v, uint primitiveId : SV_PrimitiveID, bool front : SV_IsFrontFace) : SV_Target
{
    uint2 bary = uint2(round(saturate(v.bary)*65535.0));
    return uint4(v.key | (front ? 0x80000000u : 0u),primitiveId,bary.x | (bary.y<<16u),asuint(rcp(v.position.w)));
}
