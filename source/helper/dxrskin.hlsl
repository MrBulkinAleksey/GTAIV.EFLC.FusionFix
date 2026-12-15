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

// Four exclusive block offsets per 64 input descriptors. Two ballot words
// per list preserve source order across wave sizes and partial groups.
groupshared uint membership[8];
[numthreads(64,1,1)]
void GatherInstances(uint i : SV_DispatchThreadID, uint lane : SV_GroupIndex)
{
    if (lane < 8u) membership[lane] = 0u;
    GroupMemoryBarrierWithGroupSync();
    uint mask = 0u;
    if (i < vertices) mask = bindMesh.Load(i*64u+48u) >> 24u;
    uint word = lane >> 5u;
    uint bit = 1u << (lane & 31u);
    bool pane = (mask & 14u) != 0u && !(mask & 4u) && (indices & 65535u) != 0u;
    bool emitter = (mask & 4u) != 0u && (indices >> 16u) != 0u;
    bool caster = (mask & 1u) != 0u && (bones & 65535u) != 0u;
    bool world = (mask & 25u) != 0u && (bones >> 16u) != 0u;
    if (pane) InterlockedOr(membership[word],bit);
    if (emitter) InterlockedOr(membership[2u+word],bit);
    if (caster) InterlockedOr(membership[4u+word],bit);
    if (world) InterlockedOr(membership[6u+word],bit);
    GroupMemoryBarrierWithGroupSync();
    if (!(pane || emitter || caster || world)) return;
    uint4 starts = palette.Load4((i >> 6u)*16u);
    starts.yz += uint2(indices & 65535u, (indices & 65535u)+(indices >> 16u));
    [unroll] for (uint k=0u; k<4u; ++k)
    {
        if (!(membership[2u*k+word] & bit)) continue;
        uint slot = starts[k] + countbits(membership[2u*k+word] & (bit-1u));
        if (word != 0u) slot += countbits(membership[2u*k]);
        [unroll] for (uint j=0; j<64u; j+=16u)
            posed.Store4(slot*64u+j,bindMesh.Load4(i*64u+j));
    }
}
