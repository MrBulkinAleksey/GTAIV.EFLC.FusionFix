#include "dxrinstance.hlsli"

// Bind buffer: indices, positions, weights and bone indices, optional oct32 normals and UVs.
// Output: positions, face normals, optional corners, tangents, pose deltas, scratch.
// Faces, corners, tangent pairs and vertex motion share one copy to the shading buffer.
ByteAddressBuffer bindMesh : register(t0);
ByteAddressBuffer palette : register(t1);
RWByteAddressBuffer posed : register(u0);
cbuffer Counts : register(b0) { uint vertices; uint indices; uint bones; uint poseFlags; };

uint PackNormal(float3 n)
{
    float len = abs(n.x) + abs(n.y) + abs(n.z);
    if (!(len > 1e-8) || !isfinite(len)) return 0xffffffffu;
    n /= len;
    float2 xy = n.z >= 0 ? n.xy : (1.0 - abs(n.yx)) * float2(n.x >= 0 ? 1 : -1,n.y >= 0 ? 1 : -1);
    uint2 bits = uint2(round(saturate(0.5 * xy + 0.5) * 65535.0));
    // Reserve all ones for singular transforms. All four corners encode -Z.
    uint code = bits.x | (bits.y << 16u);
    return code == 0xffffffffu ? 0u : code;
}

uint CornerStart() { return vertices*12u + (indices/3u)*4u; }
uint TangentStart() { return CornerStart() + ((poseFlags & 1u) ? indices*4u : 0u); }
uint MotionStart() { return TangentStart() + ((poseFlags & 2u) ? (indices/3u)*8u : 0u); }
uint ScratchStart() { return MotionStart() + ((poseFlags & 4u) ? vertices*8u : 0u); }

// Capture the old local pose before overwriting the persistent vertex.
// Half precision deltas preserve small motion far from the local origin.
void StorePose(uint i, float3 position)
{
    if (poseFlags & 4u)
    {
        float3 delta = 0.0;
        if (poseFlags & 8u) delta = asfloat(posed.Load3(i*12u))-position;
        uint3 code = f32tof16(all(isfinite(delta)) ? clamp(delta,-65504.0,65504.0) : 0.0);
        posed.Store2(MotionStart()+8u*i,uint2(code.x | (code.y<<16u),code.z));
    }
    posed.Store3(i*12u,asuint(position));
}

float2 BindUV(uint i)
{
    uint base = indices*4u + vertices*((poseFlags & 1u) ? 24u : 20u);
    uint uv = bindMesh.Load(base+i*4u);
    uint2 channels = uint2(uv & 65535u,uv >> 16u);
    return (poseFlags & 16u) ? float2(channels)*(1.0/65535.0) : f16tof32(channels);
}

void PoseNormal(uint i, float3 x, float3 y, float3 z)
{
    uint word = bindMesh.Load(indices*4u + vertices*20u + i*4u);
    float2 uv = float2(word & 65535u, word >> 16u)*(2.0/65535.0)-1.0;
    float3 n = float3(uv,1.0-abs(uv.x)-abs(uv.y));
    if (n.z < 0.0) n.xy = (1.0-abs(uv.yx))*float2(uv.x >= 0 ? 1 : -1,uv.y >= 0 ? 1 : -1);
    // Columns of the cofactor matrix transform normals under nonuniform scale.
    float3 cofactor = cross(y,z);
    float determinant3 = dot(x,cofactor);
    float3 transformed = n.x*cofactor + n.y*cross(z,x) + n.z*cross(x,y);
    uint code = abs(determinant3) > 1e-7 ? PackNormal(transformed*sign(determinant3)) : 0xffffffffu;
    posed.Store(ScratchStart()+i*4u,code);
}

[numthreads(64,1,1)]
void Skin(uint i : SV_DispatchThreadID)
{
    if (i >= vertices) return;
    uint base = indices * 4;
    float3 p = asfloat(bindMesh.Load3(base + 12*i));
    if (!bones)
    {
        float3 lo = asfloat(palette.Load3(0));
        float3 inv = asfloat(palette.Load3(12));
        float3 unit = (p-lo)*inv;
        float3 uvw = 2.0*saturate(unit);
        float3 dx = float3(1,0,0), dy = float3(0,1,0), dz = float3(0,0,1);
        float3 scale = 2.0*inv*step(0.0,unit)*step(unit,1.0);
        uint3 cell = min((uint3)uvw,1u);
        uvw -= float3(cell);
        float3 delta = 0.0;
        [unroll] for (uint c = 0; c < 8; ++c)
        {
            float3 w = lerp(1.0-uvw,uvw,float3(c&1u,(c>>1u)&1u,c>>2u));
            uint node = cell.x + (c&1u) + 3u*(cell.y + ((c>>1u)&1u)) + 9u*(cell.z + (c>>2u));
            float3 displacement = asfloat(palette.Load3(48+node*12));
            delta += w.x*w.y*w.z * displacement;
            if (poseFlags & 1u)
            {
                // Differentiate the same trilinear displacement as the vertices.
                float3 gradient = scale * float3((c&1u) ? 1 : -1,(c&2u) ? 1 : -1,(c&4u) ? 1 : -1);
                dx += (gradient.x*w.y*w.z)*displacement;
                dy += (gradient.y*w.x*w.z)*displacement;
                dz += (gradient.z*w.x*w.y)*displacement;
            }
        }
        StorePose(i,p+delta);
        if (poseFlags & 1u) PoseNormal(i,dx,dy,dz);
        return;
    }
    uint2 blend = bindMesh.Load2(base + vertices * 12 + i * 8);
    float3 result = 0;
    float total = 0;
    float3 axisX = 0, axisY = 0, axisZ = 0;
    [unroll] for (uint j = 0; j < 4; ++j)
    {
        uint b = (blend.y >> (j*8)) & 255u;
        uint w = (blend.x >> (j*8)) & 255u;
        if (!w || b >= bones) continue;
        uint m = b*48;
        float3 x = asfloat(palette.Load3(m)), y = asfloat(palette.Load3(m+12)), z = asfloat(palette.Load3(m+24));
        result += float(w)*(p.x*x + p.y*y + p.z*z + asfloat(palette.Load3(m+36)));
        if (poseFlags & 1u)
        {
            axisX += float(w)*x;
            axisY += float(w)*y;
            axisZ += float(w)*z;
        }
        total += float(w);
    }
    bool valid = total > 2.55 && all(isfinite(result));
    StorePose(i,valid ? result / total : p);
    if (poseFlags & 1u)
    {
        if (valid) PoseNormal(i,axisX/total,axisY/total,axisZ/total);
        else posed.Store(ScratchStart()+i*4u,0xffffffffu);
    }
}

[numthreads(64,1,1)]
void Faces(uint i : SV_DispatchThreadID)
{
    if (i >= indices / 3u) return;
    uint3 v = bindMesh.Load3(i * 12);
    uint packed = 0x7fff7fffu;
    uint2 axes = 0u;
    if (all(v < vertices))
    {
        float3 p = asfloat(posed.Load3(v.x*12));
        float3 e1 = asfloat(posed.Load3(v.y*12)) - p;
        float3 e2 = asfloat(posed.Load3(v.z*12)) - p;
        if (poseFlags & 2u)
        {
            float2 uv = BindUV(v.x);
            float2 a = BindUV(v.y)-uv, b = BindUV(v.z)-uv;
            float det = a.x*b.y - a.y*b.x;
            if (isfinite(det) && abs(det) > 1e-10)
            {
                uint2 pair = uint2(PackNormal(sign(det)*(e1*b.y-e2*a.y)),PackNormal(sign(det)*(e2*a.x-e1*b.x)));
                if (all(pair != 0xffffffffu)) axes = pair;
            }
        }
        uint face = PackNormal(cross(e1,e2));
        if (face != 0xffffffffu) packed = face;
    }
    posed.Store(vertices * 12 + 4*i, packed);
    if (poseFlags & 2u) posed.Store2(TangentStart()+i*8u,axes);
    if (poseFlags & 1u)
    {
        uint3 corners = packed;
        if (all(v < vertices))
        {
            uint3 at = ScratchStart()+v*4u;
            uint3 codes = uint3(posed.Load(at.x),posed.Load(at.y),posed.Load(at.z));
            if (all(codes != 0xffffffffu)) corners = codes;
        }
        posed.Store3(CornerStart()+i*12u,corners);
    }
}

// Four exclusive block offsets per 64 input descriptors. Two ballot words
// per list preserve source order across wave sizes and partial groups.
groupshared uint membership[8];
[numthreads(64,1,1)]
void GatherInstances(uint i : SV_DispatchThreadID, uint lane : SV_GroupIndex)
{
    if (lane < 8u) membership[lane] = 0u;
    GroupMemoryBarrierWithGroupSync();
    uint idAndMask = 0u;
    bool packed = (poseFlags & 16u) != 0u;
    uint tail = packed ? i*16u : i*64u+48u;
    if (i < (vertices & 65535u)) idAndMask = bindMesh.Load(tail);
    uint mask = idAndMask >> 24u;
    uint word = lane >> 5u;
    uint bit = 1u << (lane & 31u);
    bool pane = (mask & PaneMask) != 0u && !(mask & 4u) && (indices & 65535u) != 0u;
    bool emitter = (mask & 4u) != 0u && (indices >> 16u) != 0u;
    bool caster = (mask & 1u) != 0u && (bones & 65535u) != 0u;
    // Same membership as TopPlan::WorldMask, including planar insets.
    bool world = (mask & MainInstanceMask) != 0u && (bones >> 16u) != 0u;
    // poseFlags selects the output lists that need fresh descriptors.
    // Keep the full counts in indices/bones for the offsets of later lists.
    pane = pane && (poseFlags & 1u) != 0u;
    emitter = emitter && (poseFlags & 2u) != 0u;
    caster = caster && (poseFlags & 4u) != 0u;
    world = world && (poseFlags & 8u) != 0u;
    if (pane) InterlockedOr(membership[word],bit);
    if (emitter) InterlockedOr(membership[2u+word],bit);
    if (caster) InterlockedOr(membership[4u+word],bit);
    if (world) InterlockedOr(membership[6u+word],bit);
    GroupMemoryBarrierWithGroupSync();
    // The first offset block contains the fixed base of the world list.
    // Write only its spare slots. A zero mask keeps the live BLAS reference
    // active for future refits without making the duplicate visible.
    uint offsets = poseFlags & 0xffff0000u;
    uint padding = (poseFlags >> 5u) & 2047u;
    if (i < padding)
    {
        uint source = vertices >> 16u;
        uint dst = (bindMesh.Load(offsets+12u) + (bones >> 16u) + i) * 64u;
        uint4 pad = bindMesh.Load4(source*16u);
        pad.x &= 0x00ffffffu;
        uint src = pad.x*MetaStride + MetaCurrent;
        posed.Store4(dst,palette.Load4(src));
        posed.Store4(dst+16u,palette.Load4(src+16u));
        posed.Store4(dst+32u,palette.Load4(src+32u));
        posed.Store4(dst+48u,pad);
    }
    if (!(pane || emitter || caster || world)) return;
    uint4 starts = bindMesh.Load4(offsets+(i >> 6u)*16u);
    // The metadata copy precedes this dispatch. Read the same row-major
    // transform that the hit shader sees, once for all output lists.
    uint4 header = uint4(idAndMask,bindMesh.Load3(tail+4u));
    uint transform = (idAndMask & 0x00ffffffu)*MetaStride + MetaCurrent;
    uint4 row0 = palette.Load4(transform);
    uint4 row1 = palette.Load4(transform+16u);
    uint4 row2 = palette.Load4(transform+32u);
    starts.yz += uint2(indices & 65535u, (indices & 65535u)+(indices >> 16u));
    [unroll] for (uint k=0u; k<4u; ++k)
    {
        if (!(membership[2u*k+word] & bit)) continue;
        uint slot = starts[k] + countbits(membership[2u*k+word] & (bit-1u));
        if (word != 0u) slot += countbits(membership[2u*k]);
        posed.Store4(slot*64u,row0);
        posed.Store4(slot*64u+16u,row1);
        posed.Store4(slot*64u+32u,row2);
        posed.Store4(slot*64u+48u,header);
    }
}
