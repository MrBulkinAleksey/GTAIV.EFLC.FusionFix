float3 DecodeSrgb(float3 value)
{
    const float3 decoded = pow((value + 0.055) / 1.055, 2.4);
    return lerp(decoded, value / 12.92, step(value, 0.04045));
}

float2 UnpackHalf2(uint packed)
{
    return float2(f16tof32(packed & 0xffffu), f16tof32(packed >> 16));
}

// Bit 31 of the UV0 word offset selects UNORM16x2. All remaining
// streams, including auxiliary UVs, keep their own encodings.
uint UVWords(uint base)
{
    return base & 0x7fffffffu;
}

float2 SurfaceUV(uint base, uint tri, float3 weights)
{
    uint3 uv = surfaceUvs.Load3(UVWords(base)*4u + tri*12u);
    if (base & 0x80000000u)
        return float2(dot(float3(uv & 65535u),weights),dot(float3(uv >> 16u),weights))*(1.0/65535.0);
    return UnpackHalf2(uv.x)*weights.x + UnpackHalf2(uv.y)*weights.y + UnpackHalf2(uv.z)*weights.z;
}

uint4 TextureHeader(uint slot)
{
    return texturePool.Load4((slot-1u)*16u);
}

float MaterialLod(uint4 info, float footprint)
{
    return log2(max(1.0,footprint*sqrt(float(info.y)*float(info.z))));
}

float4 SampleTextureHeader(uint4 info, float2 uv, float lod, float4 gradients)
{
    if (info.y == 0u || info.z == 0u)
        return float4(0.24, 0.24, 0.25, 0.0);
    if ((info.w & (1u << 16u)) != 0u)
    {
        uint idx = (info.w >> 17u) & 8191u;
        float4 s;
        [branch] if (any(gradients != 0.0))
            s = bindlessTextures[NonUniformResourceIndex(idx)].SampleGrad(anisoSampler,uv,gradients.xy,gradients.zw);
        else
            s = bindlessTextures[NonUniformResourceIndex(idx)].SampleLevel(linearSampler,uv,lod);
        if ((info.w & 1u) != 0u)
            s.rgb = DecodeSrgb(s.rgb);
        return s;
    }
    // A legacy linear pool has only level zero. Expand the four taps over
    // the cone footprint without reading beyond the slot's base image.
    const int2 extent = int2(info.yz);
    const int stepSize = int(1u << uint(clamp(floor(lod),0.0,10.0)));
    const float2 texel = frac(uv) * float2(extent) - 0.5;
    const int2 corner = int2(floor(texel));
    const float2 weight = stepSize == 1 ? frac(texel) : float2(0.5,0.5);
    int2 spread = min(stepSize/2,extent-1);
    const int2 a = int2(uint2(corner-spread+extent*2)%uint2(extent));
    const int2 b = int2(uint2(corner+1+spread)%uint2(extent));
    const int2 coords[4] = { a, int2(b.x, a.y), int2(a.x, b.y), b };
    float4 c[4];
    [unroll]
    for (uint k = 0; k < 4; ++k)
    {
        const uint packed = texturePool.Load(info.x + 4u * (uint(coords[k].x) + info.y * uint(coords[k].y)));
        float3 rgb = float3(packed & 255u, (packed >> 8) & 255u, (packed >> 16) & 255u) * (1.0 / 255.0);
        if ((info.w & 1u) != 0u)
            rgb = DecodeSrgb(rgb);
        c[k] = float4(rgb, float(packed >> 24) / 255.0);
    }
    return lerp(lerp(c[0], c[1], weight.x), lerp(c[2], c[3], weight.x), weight.y);
}

float4 SampleTextureRGBALod(uint slot, float2 uv, float lod)
{
    return SampleTextureHeader(TextureHeader(slot),uv,lod,0.0);
}

float4 SampleTextureRGBA(uint slot, float2 uv)
{
    return SampleTextureRGBALod(slot, uv, 0.0);
}

// Four independent wrapping A8R8G8B8 mip chains after the opacity table.
// The UV repeat matches s13 in the deferred world shaders.
float4 DetailLevel(uint id, float2 uv, uint level)
{
    uint side = 256u >> level;
    uint start = 8192u*8u + (id-1u)*87296u + (65536u - side*side)*4u/3u;
    float2 coord = frac(uv * 4.0) * side - 0.5;
    uint2 a = uint2(int2(floor(coord))) & (side-1u);
    uint2 b = (a+1u) & (side-1u);
    float2 w = frac(coord);
    uint4 indices = uint4(a.x,b.x,a.x,b.x) + side*uint4(a.y,a.y,b.y,b.y);
    float4 values[4];
    [unroll] for (uint j = 0; j < 4; ++j)
    {
        uint p = texturePool.Load(4u*(start+indices[j]));
        values[j] = float4((p>>16)&255u,(p>>8)&255u,p&255u,p>>24) / 255.0 - 0.5;
    }
    return lerp(lerp(values[0],values[1],w.x),lerp(values[2],values[3],w.x),w.y);
}

float4 SurfaceDetail(uint id, float2 uv, float distanceToEye, float4 gradients)
{
    bool projected = any(gradients != 0.0);
    float major = length(gradients.xy), minor = length(gradients.zw);
    float lod = projected ? clamp(log2(max(1.0,1024.0*max(minor,0.5*major))),0.0,4.0) :
        min(4.0,floor(log2(max(1.0,distanceToEye*0.6))));
    uint level = uint(lod);
    bool split = major-minor >= max(0.25/1024.0,0.12*minor);
    float2 delta = split ? gradients.xy * (0.25*saturate((major-minor)*1024.0)) : 0.0;
    // Keep one bilinear decoder in DXIL for all footprints. Never fetch
    // a second mip at integral LOD or the opposite tap on circular footprints.
    uint taps = split ? 2u : 1u;
    uint levels = frac(lod) > 0.0 ? 2u : 1u;
    float4 result = 0.0;
    [loop] for (uint j = 0u; j < levels*taps; ++j)
    {
        uint next = j / taps;
        float weight = next ? frac(lod) : 1.0-frac(lod);
        result += weight * DetailLevel(id,uv + ((j & 1u) ? delta : -delta),level+next);
    }
    return result / float(taps);
}

float3 SampleTexturePool(uint slot, float2 uv)
{
    return SampleTextureRGBA(slot, uv).rgb;
}

float SampleTextureAlpha(uint slot, float2 uv)
{
    const uint4 info = texturePool.Load4((slot - 1u) * 16u);
    if (info.y == 0u || info.z == 0u)
        return 1.0;
    if ((info.w & (1u << 16u)) != 0u)
    {
        uint idx = (info.w >> 17u) & 8191u;
        return bindlessTextures[NonUniformResourceIndex(idx)].SampleLevel(linearSampler, uv, 0.0).a;
    }
    const uint2 extent = info.yz;
    const uint2 coord = min(uint2(frac(uv) * float2(extent)), extent - 1u);
    const uint packed = texturePool.Load(info.x + 4u * (coord.x + extent.x * coord.y));
    return float((packed >> 24) & 255u) * (1.0 / 255.0);
}

// Emissive materials reserve the upper half of materialSlots for the draw index.
// Missing or ambiguous draws keep their original UVs and material multiplier.
float2 EmissionUV(uint slots, float2 uv, inout float strength, out bool animated, out float uvArea)
{
    animated = false;
    uvArea = 1.0;
    const uint draw = slots >> 16;
    if (draw == 0u || draw > 512u) return uv;
    const float4 v = emissionRows[2u * draw - 1u];
    const uint index = draw - 1u;
    animated = (signChanges[index >> 7u][(index >> 5u) & 3u] & (1u << (index & 31u))) != 0u;
    if (v.w == 0.0) return uv;
    const float4 u = emissionRows[2u * draw - 2u];
    strength = u.w;
    // Translation scrolls an image without changing its footprint.
    uvArea = abs(u.x*v.y - u.y*v.x);
    return float2(dot(u.xyz, float3(uv, 1.0)), dot(v.xyz, float3(uv, 1.0)));
}

// Complementary stochastic coverage. All siblings and their parent see
// the same random variable for a given world ray, independent of hit order.
bool KeepLod(uint surface, float3 direction)
{
    if (!(surface & 1024u)) return true;
    uint3 bits = asuint(direction);
    uint temporal = (flags & FlagHistoryValid) ? (frame*131u) : 0u;
    uint seed = Hash(bits.x ^ Hash(bits.y) ^ Hash(bits.z) ^ (surface >> 24u) ^ temporal);
    return KeepLodSample(surface,seed % 255u);
}

// Coarse rays can skip texture reads but must still pick exactly one
// side of a geometry transition.
bool KeepDistantLod(uint instanceId, float3 direction)
{
    if (!(passOptions.w & HasLodTransitions)) return true;
    return KeepLod(instanceMeta.Load(instanceId * MetaStride + MetaSurface),direction);
}

float PixelCone();
float3x4 InstanceTransform(uint instanceId);
float3 TransformSurfaceNormal(float3x4 transform, float3 local);

// Each layer can have its own UV tiling and animation. The
// transformed unit normal has the triangle's world/object area ratio as
// its length. Project that area onto the plane perpendicular to the ray.
float ProjectedFootprint(uint uvBase, uint tri, float3 areaNormal, float3 direction, float distanceToLayer, float uvArea)
{
    if (uvBase <= tri || uvArea <= 0.0) return 0.0;
    float density = asfloat(surfaceUvs.Load((uvBase-1u-tri)*4u));
    if (!(density > 0.0) || !isfinite(density)) return 0.0;
    float projected = max(abs(dot(areaNormal,direction)),0.15*length(areaNormal));
    float footprint = distanceToLayer*PixelCone()*density*sqrt(uvArea/max(1e-6,projected));
    return isfinite(footprint) ? footprint : 0.0;
}

float ProjectedTextureLod(uint4 header, uint normalBase, uint uvBase, uint tri, float3x4 transform,
    float3 direction, float distanceToLayer, float uvArea)
{
    float3 local = UnpackOctUint(surfaceNormals.Load((normalBase+tri)*4u));
    float footprint = ProjectedFootprint(uvBase,tri,TransformSurfaceNormal(transform,local),
        direction,distanceToLayer,uvArea);
    return footprint > 0.0 ? MaterialLod(header,footprint) : 0.0;
}

bool AcceptCandidateAlpha(uint instanceId, uint primitiveId, float2 bary, float3 direction, float rayT = 0.0,
    bool lodOnly = false)
{
    [branch] if (lodOnly) return KeepDistantLod(instanceId,direction);
    const uint4 meta = instanceMeta.Load4(instanceId * MetaStride);
    const uint diffuseSlot = meta.z;
    uint surfaceBits = instanceMeta.Load(instanceId * MetaStride + MetaSurface);
    if (!KeepLod(surfaceBits,direction)) return false;
    if (diffuseSlot == 0u || (surfaceBits & 2u))
        return true;
    // A solid fixture can also have an additive pass. Its glow mask must
    // not cut holes into the underlying housing for world and shadow rays.
    if (((meta.y >> 24) & 96u) == 32u && (instanceMeta.Load(instanceId * MetaStride + MetaMaterialSlots) & 0x8000u))
        return true;
    const uint baseUV = instanceMeta.Load(instanceId * MetaStride + MetaUvOffset);
    float2 uv = SurfaceUV(baseUV,primitiveId,float3(1.0-bary.x-bary.y,bary));
    float uvArea = 1.0;
    if ((meta.y >> 24) & 32u)
    {
        bool animated;
        float unused = 0.0;
        uv = EmissionUV(instanceMeta.Load(instanceId * MetaStride + MetaMaterialSlots), uv, unused, animated, uvArea);
    }
    uint family = instanceMeta.Load(instanceId * MetaStride + MetaExtraFlags);
    {
        uint2 cell = min(uint2(frac(uv)*8.0),7u);
        uint packedMap = texturePool.Load(8192u*16u + (diffuseSlot-1u)*16u + (cell.y>>1u)*4u);
        uint opacityState = (packedMap >> (2u*(cell.x+8u*(cell.y&1u)))) & 3u;
        if (opacityState==1u) return false;
        if (opacityState==2u) return true;
    }
    float baseCutoff = cutoutDefault > 0.0 ? cutoutDefault : 0.5;
    // Filter sub-texel coverage for cards. Use the same threshold for all rays
    // through one texel in a frame, then rotate it for temporal accumulation.
    if (family & (1024u | 16384u | 32768u | 65536u))
    {
        float cutoff = (family & 65536u) ? cutoutReference.w : (family & 16384u) ? cutoutReference.y :
            (family & 32768u) ? cutoutReference.z : cutoutReference.x;
        if (cutoff <= 0.0) cutoff = baseCutoff;
        // Only ambiguous coverage cells pay for the projected footprint.
        // The clipped ray length is a conservative estimate on secondary paths.
        uint4 header = TextureHeader(diffuseSlot);
        float lod = 0.0;
        if (rayT > 0.0)
            lod = CutoutLod(ProjectedTextureLod(header,meta.x,UVWords(baseUV),primitiveId,
                InstanceTransform(instanceId),direction,rayT,uvArea));
        float coverage = SampleTextureHeader(header,uv,lod,0.0).a;
        // A moving strand has no stable history behind it. Keep the filtered
        // coverage test fixed across frames and across adjacent triangles.
        if (family & 16384u)
            return coverage >= lerp(cutoff,strandMinified > 0.0 ? strandMinified : cutoff,saturate(lod*0.5));
        if (cutoutJitter > 0.0 && (flags & FlagHistoryValid) && !(family & 32768u))
        {
            uint2 texel = uint2(frac(uv) * 256.0);
            uint seed = Hash(texel.x + texel.y*256u + primitiveId*65537u + frame*131u);
            float threshold = (float(seed & 255u)+0.5)/256.0;
            cutoff = lerp(cutoff+(threshold-0.5)*cutoutJitter,threshold,saturate(lod));
        }
        return coverage >= cutoff;
    }
    return SampleTextureAlpha(diffuseSlot, uv) >= baseCutoff;
}

float4 UnpackRgba8(uint color)
{
    return float4(color & 255u, (color >> 8) & 255u, (color >> 16) & 255u, (color >> 24) & 255u) * (1.0 / 255.0);
}

float3 LimitRadiance(float3 c, float limit)
{
    const float peak = RadiancePeak(c);
    return peak > limit ? c * (limit / peak) : c;
}

float3 ControlledVertex(uint rgba, uint base)
{
    const uint channel = rgba >> 24u;
    if (channel >= 15u) return 0.0;
    return UnpackRgba8(rgba).rgb * dimmers[base + (channel >> 2u)][channel & 3u];
}

float4 EmitterVertexColour(uint3 colours, float3 weights)
{
    return UnpackRgba8(colours.x)*weights.x + UnpackRgba8(colours.y)*weights.y + UnpackRgba8(colours.z)*weights.z;
}

float3 ControlledTriangle(uint3 colours, float3 weights, uint base)
{
    return ControlledVertex(colours.x,base)*weights.x + ControlledVertex(colours.y,base)*weights.y +
        ControlledVertex(colours.z,base)*weights.z;
}

float EmitterAlpha(bool controlled, uint slots, float coverage, float vertexAlpha)
{
    if (controlled) return coverage;
    return (slots & 0xc000u) == 0xc000u ? 1.0 : coverage*vertexAlpha;
}

// Distance-only queries retain alpha testing. Neither AO nor emissive occlusion
// needs material maps, geometric normals or previous transforms after the hit.
bool TraceDistance(RayDesc ray, out float distanceHit, bool staticOnly = false, uint rayFlags = RAY_FLAG_NONE)
{
    RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    q.TraceRayInline(scene, rayFlags, WorldMask, ray);
    while (q.Proceed())
    {
        if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE &&
            AcceptCandidateAlpha(q.CandidateInstanceID(),q.CandidatePrimitiveIndex(),q.CandidateTriangleBarycentrics(),
                q.WorldRayDirection(),q.CandidateTriangleRayT(),q.CandidateTriangleRayT() > 25.0))
            q.CommitNonOpaqueTriangleHit();
    }
    distanceHit = -1.0;
    if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT) return false;
    if (staticOnly && !(instanceMeta.Load(q.CommittedInstanceID()*MetaStride + MetaBlockerInfo) & 1u)) return false;
    distanceHit = q.CommittedRayT();
    return true;
}
