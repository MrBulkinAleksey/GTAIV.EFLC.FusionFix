// The immutable section is indices, bind positions, packed weights and bone indices.
// The output has the float3 BLAS vertices followed by one packed normal per face.
ByteAddressBuffer bindMesh : register(t0);
ByteAddressBuffer palette : register(t1);
RWByteAddressBuffer posed : register(u0);
cbuffer Counts : register(b0) { uint vertices; uint indices; uint bones; };

[numthreads(64,1,1)]
void Skin(uint i : SV_DispatchThreadID)
{
    if (i >= vertices) return;
    uint base = indices * 4;
    float3 p = asfloat(bindMesh.Load3(base + 12*i));
    if (!bones)
    {
        float3 lo = asfloat(palette.Load3(0));
        float3 uvw = 2.0 * saturate((p-lo) * asfloat(palette.Load3(12)));
        uint3 cell = min((uint3)uvw,1u);
        uvw -= float3(cell);
        float3 delta = 0.0;
        [unroll] for (uint c = 0; c < 8; ++c)
        {
            float3 w = lerp(1.0-uvw,uvw,float3(c&1u,(c>>1u)&1u,c>>2u));
            uint node = cell.x + (c&1u) + 3u*(cell.y + ((c>>1u)&1u)) + 9u*(cell.z + (c>>2u));
            delta += w.x*w.y*w.z * asfloat(palette.Load3(48+node*12));
        }
        posed.Store3(i*12, asuint(p + delta));
        return;
    }
    uint2 blend = bindMesh.Load2(base + vertices * 12 + i * 8);
    float3 result = 0;
    float total = 0;
    [unroll] for (uint j = 0; j < 4; ++j)
    {
        uint b = (blend.y >> (j*8)) & 255u;
        uint w = (blend.x >> (j*8)) & 255u;
        if (!w || b >= bones) continue;
        uint m = b*48;
        result += float(w) * (p.x * asfloat(palette.Load3(m)) + p.y * asfloat(palette.Load3(m+12)) +
            p.z * asfloat(palette.Load3(m+24)) + asfloat(palette.Load3(m+36)));
        total += float(w);
    }
    posed.Store3(i * 12, asuint(total > 2.55 && all(isfinite(result)) ? result / total : p));
}

[numthreads(64,1,1)]
void Faces(uint i : SV_DispatchThreadID)
{
    if (i >= indices / 3u) return;
    uint3 v = bindMesh.Load3(i * 12);
    uint packed = 0x7fff7fffu;
    if (all(v < vertices))
    {
        float3 p = asfloat(posed.Load3(v.x*12));
        float3 n = cross(asfloat(posed.Load3(v.y*12)) - p, asfloat(posed.Load3(v.z*12)) - p);
        float len = abs(n.x) + abs(n.y) + abs(n.z);
        if (len > 1e-8)
        {
            n /= len;
            float2 xy = n.z >= 0 ? n.xy : (1.0 - abs(n.yx)) * float2(n.x >= 0 ? 1 : -1,n.y >= 0 ? 1 : -1);
            uint2 bits = uint2(round(saturate(0.5 * xy + 0.5) * 65535.0));
            packed = bits.x | (bits.y << 16u);
        }
    }
    posed.Store(vertices * 12 + 4*i, packed);
}

// Input t0 is the full D3D12 instance list. t1 contains compact source
// indices in the order of the full list. Copy all flags, 64-bit addresses
// and original InstanceIDs verbatim, including instances in two subsets.
[numthreads(64,1,1)]
void GatherInstances(uint lane : SV_DispatchThreadID)
{
    if (lane >= vertices) return;
    uint source = palette.Load(lane*4u)*64u;
    [unroll] for (uint j=0; j<64u; j+=16u)
        posed.Store4(lane*64u+j,bindMesh.Load4(source+j));
}
