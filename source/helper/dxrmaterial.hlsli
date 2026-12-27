float3 TransformSurfaceNormal(float3x4 transform, float3 local)
{
    float3 a = transform[0].xyz, b = transform[1].xyz, c = transform[2].xyz;
    return float3(dot(cross(b,c),local),dot(cross(c,a),local),dot(cross(a,b),local));
}

float3 TriangleNormal(uint triangleIndex, float3x4 objectToWorld, float3 direction, out float3 areaNormal)
{
    const float3 objectNormal = UnpackOctUint(surfaceNormals.Load(triangleIndex * 4u));
    areaNormal = TransformSurfaceNormal(objectToWorld,objectNormal);
    float3 normal = areaNormal;
    const float lenSq = dot(normal, normal);
    normal = lenSq > 1e-20 && isfinite(lenSq) ? normal * rsqrt(lenSq) : -direction;
    return dot(normal, direction) > 0.0 ? -normal : normal;
}

float3 TriangleNormal(uint triangleIndex, float3x4 objectToWorld, float3 direction)
{
    float3 unused;
    return TriangleNormal(triangleIndex,objectToWorld,direction,unused);
}

// Protocol 39 PBR imports can place octahedral normals in the colour
// stream. A dedicated stream always wins over this legacy layout.
bool HasPbrMaps(uint surface)
{
    return (surface & 0xc000u) == 0xc000u;
}

uint CornerNormalOffset(uint address, uint dedicated, bool pbrMaps)
{
    if (!dedicated && pbrMaps) return instanceMeta.Load(address + MetaColorOffset);
    return dedicated;
}

uint CornerNormalOffset(uint address)
{
    uint dedicated = instanceMeta.Load(address + MetaNormalOffset);
    if (dedicated) return dedicated;
    return CornerNormalOffset(address,0u,HasPbrMaps(instanceMeta.Load(address + MetaSurface)));
}

// The same corner stream is used for opaque surfaces and thin interfaces.
// Cofactors transform normals correctly under nonuniform scales and reflection.
float3 ShadingNormal(uint offset, uint face, float2 bary, float3x4 transform,
    float3 incident, float3 geometric, float minCosine)
{
    [branch] if (offset)
    {
        uint3 codes = surfaceUvs.Load3(offset*4u + face*12u);
        // Flat triangles still carry three corner codes. A constant
        // normal is independent of barycentrics, including at the edges.
        float3 local = UnpackOctUint(codes.x);
        [branch] if (any(codes.yz != codes.xx))
            local = local*(1.0-bary.x-bary.y) +
                UnpackOctUint(codes.y)*bary.x + UnpackOctUint(codes.z)*bary.y;
        float3 n = TransformSurfaceNormal(transform,local);
        float n2 = dot(n,n);
        if (n2 > 1e-20 && isfinite(n2))
        {
            n *= (dot(n,incident)>0.0 ? -1.0 : 1.0)*rsqrt(n2);
            if (dot(n,geometric) > minCosine) return n;
        }
    }
    return geometric;
}

float3 VertexTint(uint c, bool packedUV)
{
    return packedUV ? float3((c>>20u)&15u,(c>>24u)&15u,c>>28u)/15.0 : UnpackRgba8(c).rgb;
}

float2 OverlayUV(uint c, bool packedUV)
{
    return packedUV ? (float2(c&1023u,(c>>10u)&1023u)-512.0)/256.0 : UnpackHalf2(c);
}

#include "dxrdecal.hlsli"

float3 ApplyDecal(RayDesc ray, float depth, float3 normal, float3 base)
{
    // A decal floating a few cm above a road spans much more ray distance at
    // grazing view angles (dh / cos(theta)). Scale the search band by 1/cos(theta)
    // so road markings ahead of the camera do not pop in only when overhead.
    float cosTheta = max(0.08, abs(dot(ray.Direction, normal)));
    float before = clamp(0.055 / cosTheta, 0.065, 0.65);
    float after = clamp(0.012 / cosTheta, 0.012, 0.12);
    ray.TMin = max(ray.TMin, depth - before);
    ray.TMax = min(ray.TMax, depth + after);
    if (EmptySegment(ray,2u)) return base;
    float4 overlay = 0;
    const uint decalPasses = (passOptions.w & HasDynamicScene) ? 2u : 1u;
    [loop] for (uint passIdx = 0u; passIdx < decalPasses; ++passIdx)
    {
        RayQuery<RAY_FLAG_FORCE_NON_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
        if (passIdx == 0u) q.TraceRayInline(scene, RAY_FLAG_NONE, 16u, ray);
        else q.TraceRayInline(dynamicScene, RAY_FLAG_NONE, 16u, ray);
        while (q.Proceed())
        {
            if (q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE) continue;
            uint address = q.CandidateInstanceID() * MetaStride;
            uint slot = instanceMeta.Load(address + MetaDiffuseTexSlot);
            if (!slot) continue;
            uint2 streams = instanceMeta.Load2(address + MetaUvOffset);
            uint2 flags = instanceMeta.Load2(address + MetaExtraFlags);
            bool masked = (flags.x & 2u) != 0u;
            if ((masked && !streams.y) || !AcceptDecalDepth(masked,depth,q.CandidateTriangleRayT())) continue;
            float2 b = q.CandidateTriangleBarycentrics();
            float3 bary = float3(1.0-b.x-b.y,b);
            uint tri = q.CandidatePrimitiveIndex();
            float4 tint = SampleTextureRGBA(slot,SurfaceUV(streams.x,tri,bary));
            if (flags.y & 2u) tint.a = 1.0;
            if (streams.y)
            {
                uint3 rgba = surfaceUvs.Load3(streams.y*4u + tri*12u);
                if (masked)
                {
                    float4 vertex = UnpackRgba8(rgba.x)*bary.x + UnpackRgba8(rgba.y)*bary.y + UnpackRgba8(rgba.z)*bary.z;
                    uint weights = instanceMeta.Load(address + MetaTint);
                    tint = float4(vertex.rgb,DecalMaskCoverage(weights,tint.r,tint.g,tint.b,vertex.a));
                }
                else
                    tint.a *= dot(float3(rgba >> 24u)/255.0,bary);
            }
            if (tint.a < 0.02) continue;
            q.CommitNonOpaqueTriangleHit();
            overlay = tint;
        }
        if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) ray.TMax = q.CommittedRayT();
    }
    return lerp(base, overlay.rgb, saturate(overlay.a));
}

float BoneCoverage(uint row, uint bone)
{
    if (bone >= 56u) return 0;
    uint word = damageTable[row*4u + (bone >> 4u)][(bone >> 2u)&3u];
    return float((word >> ((bone&3u)*8u)) & 255u) / 255.0;
}

float VertexDamage(uint row, uint data)
{
    float2 w = float2((data >> 16u)&255u,data >> 24u);
    return dot(w,float2(BoneCoverage(row,data&255u),BoneCoverage(row,(data >> 8u)&255u))) / max(1.0,w.x+w.y);
}

bool TraceShadowAny(float3 origin, float3 dir, float maxDist);

float FoamNoise(float2 p)
{
    const int2 cell = int2(floor(p));
    const float2 f = smoothstep(0.0,1.0,frac(p));
    float result = 0.0;
    [unroll]
    for (int i = 0; i < 4; ++i)
    {
        const int2 corner = int2(i & 1,i >> 1);
        const uint2 key = asuint(cell + corner);
        const float2 w = lerp(1.0 - f,f,float2(corner));
        result += w.x * w.y * float(Hash(key.x * 73856093u ^ key.y * 19349663u) >> 8) * (1.0 / 16777216.0);
    }
    return result;
}


float PixelCone()
{
    return 2.0 / max(1.0,renderSize.y*length(worldToClip[1].xyz));
}

// Resolve flakes in object space so the grain travels with a moving part.
// Fade toward the mean before a pixel footprint spans a whole cell.
float FinishGrain(float3 local, float footprint)
{
    // Rotate away from the principal modelling planes so a flat panel
    // cannot lie entirely on a cell boundary.
    float3 cell = (local-((local.x+local.y+local.z)*(2.0/3.0)))*230.0;
    uint3 id = asuint(int3(floor(cell)));
    uint h = Hash(id.x ^ Hash(id.y ^ Hash(id.z)));
    float3 center = 0.24+0.52*float3(h&255u,(h>>8u)&255u,(h>>16u)&255u)/255.0;
    float3 d = frac(cell)-center;
    float r = length(d);
    float filterWidth = clamp(footprint*115.0,0.045,0.26);
    float3 edge = min(frac(cell),1.0-frac(cell));
    float fleck = (1.0-smoothstep(0.25-filterWidth,0.25+filterWidth,r)) *
        smoothstep(0.0,filterWidth,min(edge.x,min(edge.y,edge.z)));
    return (fleck*(0.6+0.8*float(h>>24u)/255.0)-0.07)*(1.0-smoothstep(0.25,1.0,footprint*230.0));
}

float3 PoseDelta(uint word)
{
    uint2 code = surfaceUvs.Load2(word*4u);
    return float3(UnpackHalf2(code.x),f16tof32(code.y));
}

float3 PreviousPose(float3 position, uint tableOffset, uint primitiveId, float2 bary)
{
    if (!tableOffset || (tableOffset & 0x80000000u)) return position;
    uint3 words = tableOffset - surfaceUvs.Load3(tableOffset*4u+primitiveId*12u);
    return position + PoseDelta(words.x)*(1.0-bary.x-bary.y) +
        PoseDelta(words.y)*bary.x + PoseDelta(words.z)*bary.y;
}

// Solid and transmissive hits share pose interpolation and the same
// teleport limit. A stationary match bypasses this entire reconstruction.
float4 ReprojectHitMotion(uint address, uint pose, uint primitiveId, float2 bary,
    float3 objectPoint, float3 world)
{
    float4 local = float4(PreviousPose(objectPoint,pose,primitiveId,bary),1);
    float3 previous = float3(dot(asfloat(instanceMeta.Load4(address+MetaPrevious)),local),
        dot(asfloat(instanceMeta.Load4(address+MetaPrevious+16u)),local),
        dot(asfloat(instanceMeta.Load4(address+MetaPrevious+32u)),local));
    float3 delta = previous - world;
    return dot(delta,delta) < 64.0 ? float4(delta,1) : float4(0,0,0,0);
}

// The middle byte is a wetness limit on procedural finishes and a
// metallic factor on imported materials. A zero code keeps the default.
void ApplyPbrCodes(uint packed, uint profile, float2 roughMetal, inout float rough,
    inout float metal, inout float spec, inout float wetLimit)
{
    const uint3 codes = uint3(packed, packed >> 8u, packed >> 16u) & 255u;
    const float3 values = (float3(codes) - 1.0) / 254.0;
    if (codes.x) rough = (codes.x == 1u && codes.y >= 250u) ? 0.01 : max(0.045, values.x * roughMetal.x);
    if (profile >= 1u && profile <= 4u) wetLimit = values.y;
    else if (codes.y) metal = values.y * roughMetal.y;
    if (codes.z) spec = values.z;
}

bool ResolveMaterial(RayDesc ray, bool coarse, inout HitInfo info, uint instanceId,
    uint primitiveId, float2 bary, float3x4 objectToWorld, float3 objectPosition)
{
    const uint4 meta = instanceMeta.Load4(instanceId * MetaStride);
    const uint address = instanceId * MetaStride;
    const uint4 stamp = instanceMeta.Load4(address + MetaMotionKind);
    const uint4 surface = instanceMeta.Load4(address + MetaSurface);
    uint2 temporal = instanceMeta.Load2(address+MetaHistoryOwner);
    info.historyOwner = temporal.x;
    info.dynamic = info.dynamic || temporal.x != 0u;
    info.dry = (surface.x & 1u) != 0u;
    const uint profile = (surface.x & 16384u) ? ((meta.w >> 24u) & 7u) : 0u;
    float4 detail = 0.0;
    float dirtMask = -1.0;
    const uint triIndex = meta.x + primitiveId;
    float3 areaNormal;
    info.worldNormal = TriangleNormal(triIndex, objectToWorld, ray.Direction, areaNormal);
    float3 geometricNormal = info.worldNormal;
    uint2 faceOct = uint2(round(saturate(PackOctNormal(geometricNormal)*0.5+0.5)*65535.0));
    info.faceOct = max(1u,faceOct.x | (faceOct.y<<16u));

    const uint diffuseSlot = meta.z;
    const uint albedoRgb = meta.y & 0x00ffffffu;
    const bool pbrMaps = HasPbrMaps(surface.x);
    const uint normalOffset = stamp.y;
    const uint baseNormal = CornerNormalOffset(address,normalOffset,pbrMaps);
    const uint family = stamp.w & 0x00ffffffu;
    const bool plainWorld = ((meta.y >> 24u) & 255u) <= 3u && !stamp.x &&
        !(family & ~(MetaVertexVisibility | MetaMasonry | MetaPavement)) && (surface.x & 2u) &&
        !(surface.x & (16u | 128u | 256u | 1024u | 16384u));
    const bool simpleOpaque = !(qualityFlags & DisablePlainOpaque) && coarse && plainWorld &&
        (surfaceWetness.x <= 0.0 || (surface.x & 1u));
    info.worldNormal = ShadingNormal(baseNormal,primitiveId,bary,objectToWorld,ray.Direction,
        geometricNormal,normalOffset ? 0.0 : -1.0);
    float normalVariance = 0.0;
    float polished = 0.0;
    float2 roughMetal = 1.0;
    const bool flakeFinish = (surface.x & (65536u|1024u)) == 65536u && !pbrMaps;
    const uint normalLayout = ((surface.x & 1024u) || pbrMaps) ? 0u : (surface.x >> 20u) & 7u;
    const bool glossInAlpha = flakeFinish || (surface.x & (524288u|1024u)) == 524288u;
    // Reflected hits include travel from the eye to the receiver. Coarse
    // paths include probes with an independent origin and no camera segment.
    const float pathLength = info.t + (coarse ? 0.0 : length(ray.Origin-EyePosition()));
    const float incidence = max(0.15,abs(dot(geometricNormal,ray.Direction)));
    const bool isVehicle = ((meta.y >> 24) & 4u) != 0u;
    info.vehicleOwner = isVehicle ? surface.w : 0u;
    info.specular = 0.04;
    info.roughness = 0.45;
    info.coatStrength = 1.0;
    if (diffuseSlot != 0u)
    {
        const uint4 material = instanceMeta.Load4(instanceId * MetaStride + MetaUvOffset);
        const float3 vertexWeights = float3(1.0-bary.x-bary.y,bary);
        if (stamp.w & MetaVertexVisibility)
        {
            // One packed word instead of the usual colour triple.
            const uint visibility = surfaceUvs.Load((material.y + primitiveId)*4u);
            const uint3 corners = uint3(visibility,visibility >> 10u,visibility >> 20u);
            const float r = dot(float3(corners & 31u),vertexWeights)*(1.0/31.0);
            const float g = dot(float3((corners >> 5u) & 31u),vertexWeights)*(1.0/31.0);
            const float3 weights = areaLights[0].pad;
            info.ambientLoss = MaterialAmbientLoss(r,g,weights.x,weights.y,weights.z);
        }
        float2 uv = SurfaceUV(material.x,primitiveId,vertexWeights);
        float footprint = ProjectedFootprint(UVWords(material.x),primitiveId,areaNormal,ray.Direction,pathLength,1.0);
        float4 gradients = 0.0;
        const bool emissive = ((meta.y >> 24) & 32u) != 0u;
        // Code 1 is an explicitly disabled bump map. LOD transitions use
        // the same bits for coverage, and PBR maps have their own scale.
        const uint scaleCode = ((surface.x & 1024u) || pbrMaps) ? 0u : surface.x >> 25u;
        const uint normalSlot = (emissive || scaleCode == 1u) ? 0u : material.w & 65535u;
        const uint specSlot = emissive || (pbrMaps && !PbrMapAffectsFinish(meta.w)) ? 0u : material.w >> 16;
        if (emissive)
        {
            bool animated;
            float unused = 0.0;
            float uvArea;
            uv = EmissionUV(material.w, uv, unused, animated, uvArea);
            footprint *= isfinite(uvArea) && uvArea > 0.0 ? sqrt(uvArea) : 0.0;
            info.emissionChanged = animated || (nightChanged != 0u && ((meta.y >> 24) & 128u) != 0u);
            info.dynamic = info.dynamic || info.emissionChanged;
        }
        float3 tangent = 0.0;
        float handedness = 0.0;
        bool stretch = false;
#ifndef DXR_COMPACT_TRACE
        stretch = footprint > 0.0 && incidence < 0.95;
#endif
        if (!coarse && !emissive && material.z && (normalSlot || stretch))
        {
            const uint2 axes = surfaceUvs.Load2(material.z * 4u + primitiveId * 8u);
            const float3x3 rotation = (float3x3)objectToWorld;
            tangent = mul(rotation, UnpackOctUint(axes.x));
            const float3 bitangent = mul(rotation, UnpackOctUint(axes.y));
            const float3 basisNormal = cross(tangent,bitangent);
            handedness = dot(basisNormal,info.worldNormal);
#ifndef DXR_COMPACT_TRACE
            // Preserve projected UV area while stretching the footprint
            // along the grazing axis. Reuse the normal map's tangent frame.
            if (stretch && abs(dot(basisNormal,geometricNormal)) > 1e-8)
            {
                float2 major = float2(dot(ray.Direction,normalize(tangent)),dot(ray.Direction,normalize(bitangent)));
                float len2 = dot(major,major);
                if (len2 > 1e-8)
                {
                    major *= footprint * rsqrt(len2*incidence);
                    gradients = float4(major,float2(-major.y,major.x)*incidence);
                }
            }
#endif
        }
        float minLod = coarse ? 1.0 : 0.0;
        if (footprint <= 0.0)
        {
            if (coarse) minLod = clamp(log2(max(info.t,1.0)*0.25),2.0,6.0);
            else if (info.t > 45.0) minLod = clamp(log2(info.t*0.022),0.0,1.5);
        }
        float3 tex = SampleProjectedMap(diffuseSlot,uv,footprint,gradients,minLod).rgb;
        // Dry opaque world hits with no auxiliary maps only need albedo.
        // Match the common family clamps and retain all cache identifiers.
        [branch] if (simpleOpaque)
        {
            float3 base = tex;
            if (surface.x & 64u) base *= UnpackRgba8(surface.z).rgb;
            info.albedo = clamp(base, 0.02, 0.92);
            info.staticBuilding = (stamp.z & 1u) != 0u;
            info.textured = true;
            info.diffuseSlot = diffuseSlot;
            info.meshKey = meta.x;
            info.triangleKey = triIndex;
            info.family = family;
            info.roughness = (family & MetaMasonry) ? 0.67 : (family & MetaPavement) ? 0.58 : 0.45;
            info.slot = meta.w;
            return true;
        }
        [branch] if (normalSlot && abs(handedness) > 0.01)
        {
            float normalLod = MaterialLod(normalSlot,footprint);
            float4 bump = SampleProjectedMap(normalSlot,uv,0.0,gradients,normalLod);
            float normalScale = scaleCode ? float(scaleCode-1u)/32.0 : (pbrMaps ? 1.0 : 0.65);
            float2 xy = ReadNormalChannels(bump,normalLayout);
#ifndef DXR_COMPACT_TRACE
            if (normalLod > 0.0)
            {
                // Preserve the grazing footprint's aspect and orientation.
                // Mixing anisotropic and isotropic taps changes the apparent
                // slope variance even when both sample the same detail.
                float4 detailBump = SampleProjectedMap(normalSlot,uv,0.0,gradients*0.5,max(0.0,normalLod-1.0));
                float2 fine = ReadNormalChannels(detailBump,normalLayout);
                float2 delta = (xy-fine) * (scaleCode ? normalScale : 1.0);
                normalVariance = min(0.12,0.5*dot(delta,delta));
            }
#endif
            const float3 n = info.worldNormal;
            const float3 t = normalize(tangent - n * dot(tangent,n));
            const float3 b = cross(n,t) * sign(handedness);
            const float nz = sqrt(saturate(1.0 - dot(xy,xy)));
            info.worldNormal = normalize(n * max(pbrMaps ? 0.0 : 0.35,nz) +
                (t * xy.x + b * xy.y) * normalScale);
        }
        float specVariation = 0.0;
        float4 mapValue = 0.0;
        if (specSlot && (pbrMaps || !coarse))
        {
            // Broaden glossy highlights in the distance without blurring albedo.
            const uint roughCode = (surface.x & 16384u) ? meta.w & 255u : 0u;
            const float baseRough = roughCode ? float(roughCode-1u)/254.0 : info.roughness;
            const float filterScale = 1.0 + 0.4 * (1.0-saturate(baseRough)) * smoothstep(8.0,45.0,info.t);
            mapValue = SampleProjectedMap(specSlot,uv,footprint*filterScale,gradients*filterScale,0.0);
        }
        if (pbrMaps && specSlot)
            roughMetal = mapValue.gb;
        else if (!coarse && specSlot)
        {
            const float3 spec = mapValue.rgb;
            const uint channel = (meta.w >> 27u) & 3u;
            if (profile && channel)
            {
                const float intensity = channel == 1u ? spec.r : channel == 2u ? spec.g : spec.b;
                specVariation = (0.5 - intensity) * 0.5;
            }
            uint component = (surface.x>>17u)&3u;
            float reflectance = glossInAlpha ? (component==3u ? spec.b : component==2u ? spec.g : spec.r) : spec.r;
            // The instance tag retains the authored channel weights even
            // when transition coverage occupies the surface flags.
            bool maskedFinish = (stamp.w & 16u) != 0u;
            uint weightExponent = (stamp.w >> 5u) & 3u;
            if (maskedFinish || weightExponent != 0u || (surface.x & (16777216u | 1024u | 64u)) == 16777216u)
            {
                float4 weights = UnpackRgba8(surface.z);
                reflectance = saturate(dot(spec,weights.rgb)*float(1u << weightExponent));
                float power = weights.a * weights.a * 2048.0 * saturate(mapValue.a);
                info.roughness = sqrt(rsqrt(1.0 + 0.5 * power));
            }
            else
                info.roughness = flakeFinish ? pow(2.0/(2.0+190.0*mapValue.a),0.25) :
                    lerp(0.75, 0.18, glossInAlpha ? mapValue.a : spec.g);
            info.specular = lerp(0.015, 0.15, reflectance);
            if (maskedFinish)
            {
                float4 finish = UnpackRgba8(meta.w);
                polished = smoothstep(finish.x,finish.y,reflectance)*saturate(mapValue.a);
                info.specular = lerp(info.specular,reflectance*finish.z,polished);
                info.roughness *= lerp(1.0,finish.w,polished);
            }
        }
        if (profile >= 1u && profile <= 4u && !coarse && info.t < 28.0)
        {
            // Isotropic detail filtering still uses UV density on faces
            // without a tangent stream and at near-normal incidence.
            float4 detailGradients = any(gradients != 0.0) ? gradients : float4(footprint,0.0,0.0,footprint);
            detail = SurfaceDetail(profile,uv,info.t,detailGradients);
            detail.z += specVariation;
            detail *= saturate((28.0-info.t)/16.0);
            float3 relief = float3(detail.xy,detail.x-detail.y);
            info.worldNormal = normalize(info.worldNormal + 0.24*relief);
        }
        if ((surface.x & (8388608u | 1024u)) == 8388608u && albedoRgb != 0u)
        {
            // Preserve coloured decals and dark detail on a neutral base.
            const float3 paint = float3(albedoRgb & 255u, (albedoRgb >> 8) & 255u, (albedoRgb >> 16) & 255u) * (1.0 / 255.0);
            const float texMin = min(tex.r, min(tex.g, tex.b));
            const float texMax = max(tex.r, max(tex.g, tex.b));
            const float neutral = saturate(1.0 - (texMax - texMin) * 4.0) * smoothstep(0.45, 0.85, texMin);
            tex = lerp(tex, tex * paint, neutral);
        }
        else if (surface.x & 64u)
            tex *= UnpackRgba8(surface.z).rgb;
        const bool vertexTint = (stamp.w & 2u) != 0u;
        const bool overlayUV = isVehicle && surface.y && (surface.x & 4u) && material.y;
        const bool blendLayers = !isVehicle && (surface.x & 8u) && surface.y && material.y;
        const bool damage = !isVehicle && surface.w && material.y && (surface.x & 128u);
        uint3 aux = 0u;
        if ((material.y && vertexTint) || overlayUV || blendLayers || damage)
            aux = surfaceUvs.Load3(material.y * 4u + primitiveId * 12u);
        if (material.y && vertexTint)
        {
            const bool secondUV = (surface.x & 4u) != 0u;
            tex *= VertexTint(aux.x,secondUV)*vertexWeights.x + VertexTint(aux.y,secondUV)*vertexWeights.y +
                VertexTint(aux.z,secondUV)*vertexWeights.z;
        }
        if ((isVehicle && surface.y) || blendLayers)
        {
            const uint upper = surface.y >> 16u, lower = surface.y & 65535u;
            float2 uv1 = uv, blend = 1.0;
            if (overlayUV)
                uv1 = OverlayUV(aux.x,vertexTint)*vertexWeights.x + OverlayUV(aux.y,vertexTint)*vertexWeights.y +
                    OverlayUV(aux.z,vertexTint)*vertexWeights.z;
            if (blendLayers)
                blend = saturate(UnpackRgba8(aux.x).rg*vertexWeights.x + UnpackRgba8(aux.y).rg*vertexWeights.y +
                    UnpackRgba8(aux.z).rg*vertexWeights.z);
            // Only the primary stream has a projected UV density.
            if (upper && blend.r > 0.0)
            {
                float4 layer = SampleProjectedMap(upper,uv1,overlayUV ? 0.0 : footprint,
                    overlayUV ? 0.0 : gradients,overlayUV ? 0.0 : minLod);
                tex = lerp(tex,layer.rgb,isVehicle ? layer.a : blend.r);
            }
            if (lower && blend.g > 0.0)
            {
                const bool useSecond = overlayUV && !(surface.x & 8u);
                float3 layer = SampleProjectedMap(lower,useSecond ? uv1 : uv,useSecond ? 0.0 : footprint,
                    useSecond ? 0.0 : gradients,useSecond ? 0.0 : minLod).rgb;
                if (isVehicle) dirtMask = layer.r;
                else tex = lerp(tex,layer,blend.g);
            }
        }
        if (damage)
        {
            uint row = (surface.w >> 16u) - 1u;
            float coverage = dot(vertexWeights,float3(VertexDamage(row,aux.x),VertexDamage(row,aux.y),VertexDamage(row,aux.z)));
            if (coverage > 0.001)
            {
                float4 layer = SampleProjectedMap(surface.w & 65535u,uv,footprint,gradients,minLod);
                tex = lerp(tex,layer.rgb,layer.a*coverage);
            }
        }
        // Opt-in inverse illumination for diffuse maps with painted shadows.
        // Estimate the low-frequency light field without changing chromaticity.
        if (surface.x & 256u)
        {
            float3 base = 0;
            const float bakeLod = max(minLod,MaterialLod(diffuseSlot,footprint));
            [unroll] for (int k = 0; k < 4; ++k)
            {
                float2 offset = float2((k&1) ? 0.055 : -0.055, (k&2) ? 0.055 : -0.055);
                base += SampleTextureRGBALod(diffuseSlot,uv + offset,bakeLod).rgb * 0.25;
            }
            tex *= clamp(0.35 / max(0.04,dot(base,float3(0.2126,0.7152,0.0722))),0.5,2.0);
        }
        info.albedo = clamp(tex, 0.02, 0.92);
    }
    else if (albedoRgb != 0u)
    {
        const float3 rgb = float3(albedoRgb & 255u, (albedoRgb >> 8) & 255u, (albedoRgb >> 16) & 255u) * (1.0 / 255.0);
        info.albedo = clamp(rgb, 0.06, 0.90);
    }
    else
    {
        info.albedo = float3(0.45, 0.45, 0.46);
    }
    info.staticBuilding = (stamp.z & 1u) != 0u;
    info.ticker = (stamp.w & 256u) != 0u; // Animated emissive backing
    // Restrict material overrides to known shader families. Keep the texture
    // response within each family, including the coarse fallback without maps.
    info.textured = diffuseSlot != 0u;
    info.diffuseSlot = diffuseSlot;
    // The triangle offset identifies the resident BLAS even on emissive
    // materials, where meta.w holds a multiplier instead of the mesh hash.
    info.meshKey = meta.x;
    info.triangleKey = triIndex;
    info.family = (stamp.w & 0x00ffff8eu) | ((surface.x & 16u) ? 1u : 0u);
    info.foliage = (stamp.w & (1024u | 65536u)) != 0u;
    if (info.foliage)
    {
        info.specular = min(info.specular, 0.035);
        info.roughness = max(info.roughness, 0.62);
    }
    else if (stamp.w & 16384u)
    {
        // Thin cards expose subpixel changes in the normal and specular maps.
        info.specular = min(info.specular,0.045);
        info.roughness = max(info.roughness,0.48);
    }
    else if (stamp.w & 2048u)
    {
        if (!(surface.x & 16384u))
        {
            info.specular = clamp(info.specular, 0.06, 0.14);
            info.roughness = clamp(info.roughness * 0.45, 0.04, 0.24);
        }
    }
    else if (stamp.w & 512u)
    {
        info.specular = 0.04;
        info.roughness = min(info.roughness, 0.16);
    }
    else if ((meta.y >> 24) & 8u)
    {
        info.specular = min(info.specular, 0.055);
        info.roughness = max(info.roughness, 0.38);
    }
    float mud = 0.0;
    if (isVehicle && !(surface.x & 32u) && !(stamp.w & 8192u) && (stamp.w >> 24u))
    {
        if (dirtMask < 0.0) dirtMask = 1.0 - smoothstep(-0.45,0.85,objectPosition.z);
        mud = (float(stamp.w >> 24u)/255.0) * dirtMask;
    }
    // Optional texture-driven coating. Apply the finish to the pigment
    // before wetness, deposited dirt and decals change the surface.
    if (stamp.w & 1u)
    {
        float clean = 1.0-mud;
        info.coatStrength = float((meta.w & 63u)-1u)*(clean/31.0);
        float ceiling = max(0.04,float((meta.w>>6u)&31u)/31.0);
        info.roughness = lerp(info.roughness,min(info.roughness,ceiling),saturate(info.coatStrength));
        float richness = float((meta.w>>11u)&63u)/31.0;
        float3 tint = float3(uint3(meta.w>>17u,meta.w>>22u,meta.w>>27u)&31u)*0.005;
        float edge = 1.0-saturate(-dot(ray.Direction,info.worldNormal));
        float luma = dot(info.albedo,float3(0.2126,0.7152,0.0722));
        info.albedo = saturate(info.albedo + clean*((info.albedo-luma)*(richness-1.0)+tint*edge*edge));
    }
    if (stamp.w & 262144u)
    {
        info.specular = max(info.specular, 0.24);
        info.roughness = clamp(info.roughness, 0.19, 0.56);
    }
    // Keep the porous substrate rough outside the polished mask.
    if (stamp.w & (MetaMasonry | 1048576u)) info.roughness = max(info.roughness, 0.67*(1.0-polished));
    if (stamp.w & 2097152u) info.specular = clamp(info.specular,0.035,0.06);
    if (stamp.w & MetaPavement)
    {
        info.roughness = max(info.roughness,0.58);
        info.specular = min(info.specular,0.06);
    }
    float wetLimit = 0.14;
    info.customPbr = (surface.x & 16384u) != 0u;
    if (info.customPbr)
    {
        if (!profile && (info.family & 2048u)) info.coatCode = meta.w>>27u;
        ApplyPbrCodes(meta.w,profile,roughMetal,info.roughness,info.metallic,info.specular,wetLimit);
    }
    if (profile >= 1u && profile <= 4u)
    {
        // Both paths share the texture detail, so screen hits and the irradiance cache remain usable.
        info.customPbr = false;
        info.albedo *= 1.0+detail.w*0.22;
        info.roughness = saturate(info.roughness + detail.z * 0.16);
        if (meta.w & 0x80000000u)
            info.albedo = profile == 1u ? float3(0.08,0.35,1) : profile == 2u ? float3(0.1,0.9,0.8) :
                profile == 3u ? float3(0.9,0.55,0.1) : float3(0.9,0.12,0.2);
    }
    const bool cloth = ((meta.y >> 24) & 8u) || (stamp.w & 1048576u);
    float damp = isVehicle ? surfaceWetness.y : cloth ? surfaceWetness.z : surfaceWetness.x;
    damp *= smoothstep(isVehicle || cloth ? -0.5 : 0.35, 0.95, info.worldNormal.z);
    if ((stamp.w & (512u | 16384u)) || info.dry) damp = 0.0;
    if (surface.x & 16u) damp *= 0.5;
#ifndef DXR_COMPACT_TRACE
    // Limit extra roof queries to wet, nearby hits.
    if (damp > 0.01 && info.t < (coarse ? 8.0 : 28.0))
    {
        float3 origin = ray.Origin + ray.Direction * info.t + info.worldNormal * 0.04;
        if (TraceShadowAny(origin,float3(0,0,1),24.0))
        {
            info.dry = true;
            damp = 0.0;
        }
        else if (!(qualityFlags & DisableWetFilm) && !cloth && !coarse)
        {
            // Keep paint variations attached to the car. Recesses in the
            // road retain a thicker film as the exposed areas dry.
            float2 uv = isVehicle ? objectPosition.xy*3.0 : origin.xy;
            float depth = 0.68*FoamNoise(uv*0.52) + 0.32*FoamNoise(uv*2.35);
            float drying = saturate(damp - surfaceWetness.w);
            float film = saturate(damp + (depth-0.5) * (0.32+0.9*drying) * saturate(4.0*damp));
            float fade = 1.0-smoothstep(14.0,28.0,info.t);
            damp = lerp(damp,film,fade);
            wetLimit *= lerp(1.0,1.22-0.58*film,fade);
        }
    }
    if (flakeFinish && !coarse && info.t < 14.0)
    {
        float grain = FinishGrain(objectPosition,pathLength*PixelCone()*rsqrt(incidence));
        grain *= (1.0-saturate(damp))*(1.0-smoothstep(10.0,14.0,info.t));
        info.albedo = saturate(info.albedo*(1.0+0.22*grain)+0.018*grain);
        info.specular = saturate(info.specular*(1.0+0.7*grain));
        info.flakes = 1u+uint(round(saturate(grain)*2.0));
    }
#endif
    if (!(qualityFlags & DisableWetResponse) && damp > 0.001 && !info.customPbr && !profile)
    {
        // Absorbing materials darken before they develop a glossy film.
        // On exposed paint or metal the water stays on the surface.
        bool porous = cloth || (stamp.w & MetaMasonry);
        bool coated = (stamp.w & (2048u | 262144u | 2097152u)) != 0u;
        if (porous)
        {
            info.albedo *= 1.0 - 0.12*damp;
            wetLimit = max(wetLimit,0.29);
            damp *= 0.76 + 0.24*damp;
        }
        else if (coated || (stamp.w & MetaPavement))
        {
            float film = damp * saturate(0.45+surfaceWetness.w);
            wetLimit = min(wetLimit,coated ? 0.095 : 0.13);
            info.specular = lerp(info.specular,max(info.specular,coated ? 0.075 : 0.055),film);
        }
    }
    info.roughness = lerp(info.roughness, min(info.roughness, cloth ? 0.38 : wetLimit), damp);
    if (!coarse && info.t < 35.0 && budgetPressure < 0.75)
        info.albedo = ApplyDecal(ray, info.t, info.worldNormal, info.albedo);
    info.albedo *= 1.0 - damp * (cloth ? 0.28 : isVehicle ? 0.04 : 0.16);
    if (mud > 0.0)
    {
        info.albedo = lerp(info.albedo, float3(0.13,0.102,0.074), 0.48*mud);
        info.roughness = lerp(info.roughness, 0.34-0.14*damp, mud);
    }
    info.roughness = sqrt(saturate(info.roughness*info.roughness+normalVariance));
    uint motionKind = CurrentInstanceMotion(passOptions.w,stamp.x);
    if (motionKind == MotionStationary) info.motion = float4(0,0,0,1);
    else if (motionKind == MotionReproject)
        info.motion = ReprojectHitMotion(address,temporal.y,primitiveId,bary,objectPosition,ray.Origin + ray.Direction * info.t);
    info.slot = ((surface.x & 16384u) || (stamp.w & 17u)) ? Hash(meta.x ^ meta.w) : meta.w;
    info.dynamic = info.dynamic || info.ticker || ((meta.y >> 24) & (4u | 8u)) != 0u || dot(info.motion.xyz, info.motion.xyz) > 1e-6;
    return true;
}

// Metres, IOR and absorption relative to a reference sheet. Old scene
// packets have no tagged override, so keep their original response.
// Thickness, IOR, relative optical path and optional diffuse surface coverage mode.
float4 PaneOptics(uint address, bool rigid)
{
    float reference = rigid ? 0.005 : 0.012;
    uint code = instanceMeta.Load(address+MetaMeshSlot);
    if ((code>>29u) == 5u && (instanceMeta.Load(address+MetaExtraFlags) & 131072u) &&
        !(instanceMeta.Load(address+MetaSurface) & 16384u) && !(instanceMeta.Load(address+MetaAlbedoAndFlags) & 0x60000000u))
    {
        float thickness = float(code & 65535u)*1e-6;
        float ior = float((code>>16u)&4095u)*0.001;
        if (thickness > 0.0 && ior >= 1.0 && ior <= 4.0)
            return float4(thickness,ior,thickness/reference,float((code>>28u)&1u));
    }
    return float4(reference,1.5,1.0,0.0);
}

float3 GlassExitOffset(float3 dir, float3 normal, float2 optics)
{
    float3 inside = refract(dir,normal,rcp(optics.y));
    return (inside-dir*dot(inside,dir)) * (optics.x/max(0.1,-dot(normal,inside)));
}

struct SurfaceHit
{
    uint instanceId, primitiveId;
    float2 bary;
    float3 local;
    float t;
    float3 shift;
    bool front, moving;
};

bool IntersectMaterial(RayDesc ray, uint rayFlags, bool coarse, bool bend,
    out SurfaceHit surfaceHit, out float3x4 transform, uint solidMask = WorldMask)
{
    surfaceHit = (SurfaceHit)0;
    transform = (float3x4)0;
    RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> query;
#ifdef DXR_COMPACT_TRACE
    bend = false;
#endif
    float nearestPane = min(24.0,ray.TMax);
    bool panes = bend && !coarse && (!debugView || debugView == 8u) && budgetPressure < 0.5 && nearestPane > ray.TMin;
    [branch] if (panes)
    {
        RayDesc segment = ray;
        segment.TMax = nearestPane;
        panes = !EmptySegment(segment,0u);
    }
    float secondPane = nearestPane;
    float3 shift = 0.0, secondShift = 0.0;
    bool layered = !(qualityFlags & DisableLayeredGlass) && budgetPressure < 0.35;
    bool secondMoving = false;
    bool movingPane = false;
    bool hasHit = false;
    const uint scenePasses = (passOptions.w & HasDynamicScene) ? 2u : 1u;
    RayDesc searchRay = ray;
    [loop] for (uint passIdx = 0u; passIdx < scenePasses; ++passIdx)
    {
        if (passIdx == 0u) query.TraceRayInline(scene, rayFlags, solidMask | (panes ? ThinPaneMask : 0u), searchRay);
        else query.TraceRayInline(dynamicScene, rayFlags, solidMask | (panes ? ThinPaneMask : 0u), searchRay);
        while (query.Proceed())
        {
            if (query.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE) continue;
            const uint address = query.CandidateInstanceID()*MetaStride;
            if (panes && (instanceMeta.Load(address + MetaExtraFlags) & 131072u))
            {
                float paneT = query.CandidateTriangleRayT();
                if (paneT >= (layered ? secondPane : nearestPane)) continue;
                bool rigid = (instanceMeta.Load(address+MetaAlbedoAndFlags) & 0x04000000u) != 0u;
                float2 optics = PaneOptics(address,rigid).xy;
                // A diffuse sheet cannot bend the ray or consume a refraction slot.
                if (optics.y == 1.0) continue;
                uint slot = instanceMeta.Load(address+MetaDiffuseTexSlot);
                float coverage = 1.0;
                if (slot)
                {
                    float2 b = query.CandidateTriangleBarycentrics();
                    coverage = SampleTextureAlpha(slot, SurfaceUV(instanceMeta.Load(address+MetaUvOffset),query.CandidatePrimitiveIndex(),float3(1.0-b.x-b.y,b)));
                }
                if (coverage < 0.02) continue;
                const uint tri = instanceMeta.Load(address) + query.CandidatePrimitiveIndex();
                const float3 normal = TriangleNormal(tri,query.CandidateObjectToWorld3x4(),ray.Direction);
                // Parallel-sided pane. The exiting ray is parallel to the incident
                // ray and displaced by its refracted path through the glass.
                float3 offset = GlassExitOffset(ray.Direction,normal,optics) *
                    smoothstep(0.02,0.28,coverage);
                // Candidates arrive in traversal order. Retain the nearest two
                // distinct sheets without counting a laminated back face twice.
                if (paneT < nearestPane)
                {
                    if (layered && nearestPane-paneT > 0.02)
                    {
                        secondPane = nearestPane;
                        secondShift = shift;
                        secondMoving = movingPane;
                    }
                    nearestPane = paneT;
                    shift = offset;
                    movingPane = rigid;
                }
                else if (paneT-nearestPane > 0.02)
                {
                    secondPane = paneT;
                    secondShift = offset;
                    secondMoving = rigid;
                }
                continue;
            }
            if (AcceptCandidateAlpha(query.CandidateInstanceID(),query.CandidatePrimitiveIndex(),query.CandidateTriangleBarycentrics(),
                query.WorldRayDirection(),query.CandidateTriangleRayT(),coarse && query.CandidateTriangleRayT() > 25.0))
                query.CommitNonOpaqueTriangleHit();
        }
        if (query.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
        {
            hasHit = true;
            surfaceHit.t = query.CommittedRayT();
            searchRay.TMax = surfaceHit.t;
            surfaceHit.front = query.CommittedTriangleFrontFace();
            surfaceHit.instanceId = query.CommittedInstanceID();
            surfaceHit.primitiveId = query.CommittedPrimitiveIndex();
            surfaceHit.bary = query.CommittedTriangleBarycentrics();
            surfaceHit.local = mul(query.CommittedWorldToObject3x4(),float4(ray.Origin + ray.Direction*surfaceHit.t,1.0));
            transform = query.CommittedObjectToWorld3x4();
        }
    }
    if (!hasHit) return false;
    if (panes && layered && secondPane + 0.015 < surfaceHit.t)
    {
        shift += secondShift;
        movingPane = movingPane || secondMoving;
    }
    if (panes && nearestPane + 0.015 < surfaceHit.t && dot(shift,shift) > 1e-6)
    {
        surfaceHit.shift = shift;
        surfaceHit.moving = movingPane;
        ray.Origin += shift;
        ray.TMin = nearestPane + 0.001;
        hasHit = false;
        searchRay = ray;
        [loop] for (uint passIdx = 0u; passIdx < scenePasses; ++passIdx)
        {
            if (passIdx == 0u) query.TraceRayInline(scene, rayFlags, solidMask, searchRay);
            else query.TraceRayInline(dynamicScene, rayFlags, solidMask, searchRay);
            while (query.Proceed())
                if (query.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE &&
                    AcceptCandidateAlpha(query.CandidateInstanceID(), query.CandidatePrimitiveIndex(), query.CandidateTriangleBarycentrics(), query.WorldRayDirection(),query.CandidateTriangleRayT()))
                    query.CommitNonOpaqueTriangleHit();
            if (query.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
            {
                hasHit = true;
                surfaceHit.t = query.CommittedRayT();
                searchRay.TMax = surfaceHit.t;
                surfaceHit.front = query.CommittedTriangleFrontFace();
                surfaceHit.instanceId = query.CommittedInstanceID();
                surfaceHit.primitiveId = query.CommittedPrimitiveIndex();
                surfaceHit.bary = query.CommittedTriangleBarycentrics();
                surfaceHit.local = mul(query.CommittedWorldToObject3x4(),float4(ray.Origin + ray.Direction*surfaceHit.t,1.0));
                transform = query.CommittedObjectToWorld3x4();
            }
        }
        if (!hasHit) return false;
    }

    return true;
}

float3x4 InstanceTransform(uint instanceId)
{
    uint base = instanceId * MetaStride + MetaCurrent;
    return float3x4(asfloat(instanceMeta.Load4(base)),asfloat(instanceMeta.Load4(base+16u)),
        asfloat(instanceMeta.Load4(base+32u)));
}

bool EvaluateSurface(RayDesc ray, bool coarse, SurfaceHit surfaceHit, float3x4 transform, out HitInfo info)
{
    info = (HitInfo)0;
    info.t = surfaceHit.t;
    info.frontFace = surfaceHit.front;
    info.paneOffset = surfaceHit.shift;
    info.dynamic = surfaceHit.moving;
    ray.Origin += surfaceHit.shift;
    return ResolveMaterial(ray,coarse,info,surfaceHit.instanceId,surfaceHit.primitiveId,surfaceHit.bary,
        transform,surfaceHit.local);
}

bool TraceMaterial(RayDesc ray, uint rayFlags, bool coarse, out HitInfo info, bool bend = false,
    uint solidMask = WorldMask)
{
    SurfaceHit surfaceHit;
    float3x4 transform;
    if (IntersectMaterial(ray,rayFlags,coarse,bend,surfaceHit,transform,solidMask))
        return EvaluateSurface(ray,coarse,surfaceHit,transform,info);
    info = (HitInfo)0;
    info.t = -1.0;
    return false;
}
