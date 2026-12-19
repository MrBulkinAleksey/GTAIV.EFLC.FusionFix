// Both primary-ray and raster visibility resolve to a common surface.
// Raster cutouts can continue through the same TLAS as the camera rays.
Texture2D<uint4> rasterVisibility : register(t21);
struct EffectCorner { float3 offset; uint uv; };
struct SceneBillboard
{
    float3 position; float radius;
    float3 color; float opacity;
    float2 size; float2 uvMin;
    float2 uvMax;
    uint textureSlot; uint flags;
    EffectCorner corners[3];
    uint3 colors;
    float rotation;
};
StructuredBuffer<SceneBillboard> sceneBillboards : register(t22);
Texture2D<float4> hudOverlayTex : register(t23);
struct RasterSurface
{
    uint4 geometry; // ray distance, oct normal, albedo RG, B and specular
    uint4 material; // roughness and metal, family and flags, owner or static face, previous depth
    uint2 panes; // transmission, optional diffuse pigment, oct normal or debug status
};
RWStructuredBuffer<RasterSurface> rasterSurfaces : register(u36);
RWStructuredBuffer<uint> firstArgs : register(u69);
RWStructuredBuffer<uint> secondArgs : register(u70);
RWStructuredBuffer<uint> thirdArgs : register(u71);
RWStructuredBuffer<uint> waterJobs : register(u72);
RWStructuredBuffer<uint> waterArgs : register(u73);
#include "dxrhitqueue.hlsli"
static const uint WaterJobCount = 34u;
// Shared by visibility, composition and the existing asynchronous stats readback.
static const uint CameraWaterState = 35u;
static const uint CameraWaterLevel = 36u;
// Draw arguments are dead after visibility. Keep these next to the water counts.
static const uint FilmRays = 37u;
static const uint FilmFallback = 38u;
static const uint FilmCamera = 39u;
static const uint FilmEnvironment = 40u;
static const uint FilmJobs = 41u;
static const uint WaterOverhead = 1u;
static const uint CameraSubmerged = 2u;
static const uint PrimaryWaterJob = 1u << 30;
static const uint SpecularWaterJob = 1u << 31;
RWStructuredBuffer<uint4> worldBounce : register(u42);
RWTexture2D<float4> rasterHistoryA : register(u38);
RWTexture2D<float4> rasterHistoryB : register(u39);
RWTexture2D<float> rasterDepth : register(u40);
RWTexture2D<float2> rasterMotion : register(u41);
Texture2D<float2> resolvedMotion : register(t33);
RWTexture2D<float4> rasterDiffuseAlbedo : register(u44);
// The offline replay client can use the unused diffuse guide for one
// linear output. It never replaces a live upscaler guide or final colour.
uint CameraOutput() { return splitOptions.x >> 8u; }
void WriteCameraOutput(uint2 p, float3 rgb)
{
    rasterDiffuseAlbedo[p] = float4(all(isfinite(rgb)) ? clamp(rgb,0.0,65504.0) : 0.0,1.0);
}
RWTexture2D<float4> rasterSpecularAlbedo : register(u45);
RWTexture2D<float4> rasterNormalRoughness : register(u46);
RWTexture2D<float4> rasterSpecHistoryA : register(u47);
RWTexture2D<float4> rasterSpecHistoryB : register(u48);
RWTexture3D<float4> cloudBaseVolUav : register(u49);
RWTexture3D<float4> cloudDetailVolUav : register(u50);
RWTexture2D<float4> skyCloudLutUav : register(u51);
RWTexture2D<float4> cloudsHistoryA : register(u52);
RWTexture2D<float4> cloudsHistoryB : register(u53);
RWTexture2D<float4> filterScratch : register(u54);
RWTexture2D<float4> momentsA : register(u55);
RWTexture2D<float4> momentsB : register(u56);
RWTexture2D<float4> skyTransmittanceLutUav : register(u57);
RWTexture2D<float2> nrdInMv : register(u58);
RWTexture2D<float4> nrdInNormalRoughness : register(u59);
RWTexture2D<float> nrdInViewZ : register(u60);
RWTexture2D<float4> nrdInDiff : register(u61);
RWTexture2D<float4> nrdInSpec : register(u62);
RWTexture2D<float> nrdInPenumbra : register(u63);
Texture2D<float4> nrdOutDiff : register(t28);
Texture2D<float4> nrdOutSpec : register(t29);
Texture2D<float4> farHorizonTex : register(t30);
Texture2D<float> nrdOutShadow : register(t31);

uint RasterHalf(float2 v)
{
    uint2 packed = f32tof16(v);
    return packed.x | (packed.y << 16u);
}

RayDesc CameraSegment(uint2 p)
{
    bool valid;
    float3 nearPos = UnprojectRelative(float2(p)+0.5,0.0,valid);
    RayDesc ray;
    ray.Origin = EyePosition();
    ray.TMin = valid ? max(1e-5,length(nearPos)) : 0.01;
    ray.Direction = valid ? nearPos/ray.TMin : float3(0,0,1);
    ray.TMax = max(ray.TMin+1.0,farClip*ray.TMin/max(nearClip,1e-5));
    return ray;
}

void RasterCount(uint kind)
{
    uint n = WaveActiveCountBits(true);
    if (WaveIsFirstLane()) InterlockedAdd(rasterCounts[kind],n);
}

// MaxInstances is 32768. Zero means no reusable face. Large meshes
// keep normal shading rather than aliasing a truncated primitive ID.
uint RasterFace(SurfaceHit surface)
{
    return surface.instanceId < 32768u && surface.primitiveId < 131071u ?
        ((surface.primitiveId+1u)<<15u) | surface.instanceId : 0u;
}

bool RasterHit(uint4 packed, RayDesc ray, out HitInfo hit, out uint face, out uint resolvedId)
{
    resolvedId = 0u;
    face = 0u;
    hit = (HitInfo)0;
    uint key = packed.x & 65535u;
    if (!key) return false;
    float t = asfloat(packed.w) / max(1e-6,dot(worldToClip[3].xyz,ray.Direction));
    if (!isfinite(t) || t <= ray.TMin || t >= ray.TMax) return false;
    uint id = key-1u;
    float2 bary = float2(packed.z & 65535u,packed.z >> 16u) / 65535.0;
    if ((packed.x & 0x40000u) && !AcceptCandidateAlpha(id,packed.y,bary,ray.Direction,t))
    {
        if (parity == 15u) return false;
        RasterCount(7u);
        SurfaceHit behind;
        float3x4 transform;
        if (!IntersectMaterial(ray,RAY_FLAG_NONE,false,false,behind,transform,CameraMask)) return false;
        resolvedId = behind.instanceId;
        face = RasterFace(behind);
        return EvaluateSurface(ray,false,behind,transform,hit);
    }
    float3x4 m = InstanceTransform(id);
    // Invert the affine transform, including mirrored and nonuniform scales.
    float3 a = m[0].xyz, b = m[1].xyz, c = m[2].xyz;
    float det = dot(a,cross(b,c));
    if (abs(det) < 1e-10) return false;
    float3 offset = (ray.Origin-float3(m[0].w,m[1].w,m[2].w)) + t*ray.Direction;
    float3 local = (offset.x*cross(b,c)+offset.y*cross(c,a)+offset.z*cross(a,b))/det;
    SurfaceHit visible = (SurfaceHit)0;
    visible.instanceId = id;
    visible.primitiveId = packed.y;
    visible.bary = bary;
    visible.local = local;
    visible.t = t;
    visible.moving = (packed.x & 0x20000u) != 0u;
    visible.front = (packed.x & 0x80000000u) != 0u;
    if (giMode & RasterIndependent) PreferFacingSide(ray,m,visible);
    resolvedId = visible.instanceId;
    face = RasterFace(visible);
    return EvaluateSurface(ray,false,visible,m,hit);
}

void PackRasterMaterial(HitInfo hit, bool water, bool moving, inout RasterSurface s)
{
    uint2 oct = uint2(round(saturate(PackOctNormal(hit.worldNormal)*0.5+0.5)*65535.0));
    s.geometry = uint4(asuint(hit.t),oct.x | (oct.y << 16u),RasterHalf(hit.albedo.rg),
        RasterHalf(float2(hit.albedo.b,hit.specular)));
    // A layered surface shares the high half-word between base F0 (10 bits)
    // and coating weight (6 bits). Albedo stays FP16 on every surface.
    if (hit.family & 2048u)
        s.geometry.w = (s.geometry.w & 65535u) | (uint(round(saturate(hit.specular)*1023.0))<<16u) |
            (uint(round(clamp(hit.coatStrength,0.0,2.0)*31.0))<<26u);
    // Reuse family bits 1..5 for coat roughness and 6..7 for the flake response.
    // Ticker already has bit 25. Preserve rain exclusion in its former duplicate.
    uint bits = (hit.family & 0xfffe01u) | (hit.dry ? 256u : 0u) | (hit.coatCode<<1u) | (hit.flakes<<6u) | (moving ? 1u<<24 : 0u) | (hit.ticker ? 1u<<25 : 0u) |
        (hit.customPbr ? 1u<<26 : 0u) | (hit.foliage ? 1u<<27 : 0u) | (water ? 1u<<28 : 0u) |
        (hit.frontFace ? 1u<<29 : 0u) | (hit.staticBuilding ? 1u<<30 : 0u);
    // Roughness 11, metallic 8, rigid owner 1, pane reflectance 10,
    // pane distance 2. The pane payload is packed separately.
    uint2 rm = uint2(round(saturate(float2(hit.roughness,hit.metallic))*float2(2047,255)));
    s.material.xy = uint2(rm.x | (rm.y<<11u) | (hit.vehicleOwner ? 1u<<19u : 0u),bits);
}

float2 RasterRoughMetal(RasterSurface s)
{
    return float2(s.material.x & 2047u,(s.material.x>>11u)&255u)/float2(2047,255);
}

// Keep the high two bits of x available for distance. A low tag in y
// selects the compact layout only where the sheet has diffuse colour.
// Each word holds one RGB6 triplet and part of the octahedral normal.
uint2 PackPane(float3 transmission, VehiclePane pane)
{
    float2 n = saturate(PackOctNormal(pane.normal)*0.5+0.5);
    // A translated or rotating sheet has no static virtual image. Keep the
    // mixed pane velocity until the previous plane is known.
    bool moving = pane.motion.w > 0.0 ? dot(pane.motion.xyz,pane.motion.xyz)>1e-8 :
        instanceMeta.Load(pane.instanceId*MetaStride+MetaHistoryOwner) != 0u;
    if (any(pane.diffuse > 0.0))
    {
        uint3 t = uint3(round(saturate(transmission)*63.0));
        uint3 d = uint3(round(sqrt(saturate(pane.diffuse))*63.0));
        uint2 oct = uint2(round(n*4095.0));
        return uint2(t.x | (t.y<<6u) | (t.z<<12u) | (oct.x<<18u),
                     1u | (d.x<<1u) | (d.y<<7u) | (d.z<<13u) | (oct.y<<19u) | (moving ? 0x80000000u : 0u));
    }
    uint3 rgb = uint3(round(saturate(transmission)*1023.0));
    uint2 oct = uint2(round(n*65535.0));
    return uint2(rgb.x | (rgb.y<<10u) | (rgb.z<<20u), (oct.x & ~3u) | (oct.y<<16u) | (moving ? 2u : 0u));
}

void UnpackPane(uint2 packed, out float3 transmission, out float3 diffuse, out float3 normal)
{
    uint x = packed.x, y = packed.y;
    if (y & 1u)
    {
        transmission = float3(x&63u,(x>>6u)&63u,(x>>12u)&63u)/63.0;
        diffuse = float3((y>>1u)&63u,(y>>7u)&63u,(y>>13u)&63u)/63.0;
        diffuse *= diffuse;
        normal = UnpackOctNormal(float2((x>>18u)&4095u,(y>>19u)&4095u)*(2.0/4095.0)-1.0);
    }
    else
    {
        transmission = float3(x&1023u,(x>>10u)&1023u,(x>>20u)&1023u)/1023.0;
        diffuse = 0.0;
        normal = UnpackOctUint((y & ~3u) | 2u);
    }
}

float RasterPaneDistance(RasterSurface s)
{
    // Positive float with eight exponent bits and twelve mantissa bits.
    uint code = (s.material.w>>16u) | ((s.material.x>>30u)<<16u) | ((s.panes.x>>30u)<<18u);
    return asfloat(code<<11u);
}

float WaterSample(int2 cell, bool detail)
{
    if (any(cell<0) || any(cell>=64)) return 65504.0;
    uint i = uint(cell.y*64+cell.x);
    uint data = detail ? detailCells[i>>4u][(i>>2u)&3u] : waterCells[i>>4u][(i>>2u)&3u];
    uint code = (data>>((i&3u)*8u))&255u;
    if (!code) return 65504.0;
    if (code > min(detail ? detailLevelCount : waterLevelCount,16u)) return -65504.0;
    uint k = code-1u;
    return detail ? detailLevels[k>>2u][k&3u] : waterLevels[k>>2u][k&3u];
}

float LocalWater(float2 pos, bool requireKnown = false)
{
    if (!waterLevelCount && !detailLevelCount) return 0.0;
    float coarse = WaterSample(int2(floor(pos*0.25))-waterGridOrigin,false);
    // Unmapped cells can extend the distant ocean. They cannot establish
    // camera immersion while the producer is still populating a grid.
    if (!waterLevelCount || coarse == 65504.0) coarse = requireKnown ? -65504.0 : 0.0;
    float2 xy = pos-float2(detailWaterOrigin)-0.5;
    if (!detailLevelCount || any(xy < -1.0) || any(xy >= 64.0)) return coarse;
    int2 base = int2(floor(xy));
    float wet = 0.0, best = 0.0, height = coarse;
    // Interpolate coverage, retaining a real level at adjacent pools.
    [unroll] for (int i=0;i<4;++i)
    {
        int2 d = int2(i&1,i>>1);
        float2 w = lerp(1.0-frac(xy),frac(xy),float2(d));
        float z = WaterSample(base+d,true);
        if (z == 65504.0) z = coarse;
        if (z == -65504.0) continue;
        wet += w.x*w.y;
        if (w.x*w.y > best) { best = w.x*w.y; height = z; }
    }
    return wet >= 0.5 ? height : -65504.0;
}

// A height field can also describe a river above a dry passage. Probe
// only the segment up to the water surface. A bridge above it is irrelevant.
// Ignore moving objects and foliage so a passing boat cannot change the medium.
bool WaterColumnCovered(float3 origin, float depth)
{
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = float3(0,0,1);
    ray.TMin = 0.01;
    ray.TMax = depth-0.01;
    RayQuery<RAY_FLAG_FORCE_NON_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH |
        RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    q.TraceRayInline(scene,RAY_FLAG_NONE,CameraMask,ray);
    while (q.Proceed())
    {
        if (q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE) continue;
        uint id = q.CandidateInstanceID();
        uint address = id*MetaStride;
        if (instanceMeta.Load(address+MetaHistoryOwner) || ((instanceMeta.Load(address+MetaAlbedoAndFlags)>>24u)&12u)) continue;
        if (instanceMeta.Load(address+MetaExtraFlags) & (1024u | 16384u | 32768u | 65536u)) continue;
        if (AcceptCandidateAlpha(id,q.CandidatePrimitiveIndex(),q.CandidateTriangleBarycentrics(),
            ray.Direction,q.CandidateTriangleRayT())) q.CommitNonOpaqueTriangleHit();
    }
    return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
}

uint ClassifyCameraWater(float3 eye, out float level)
{
    level = -65504.0;
    if (!(giMode & RasterIndependent) || !waterFlags) return 0u;
    level = LocalWater(eye.xy,true);
    float depth = level-eye.z;
    if (!(depth > 0.05)) return 0u;
    // A fixed world-space footprint avoids switching at narrow beams or
    // seams as the view rotates. Stop once either side has a majority.
    float radius = min(0.65,depth*0.25);
    uint covered = 0u;
    [loop] for (uint i=0u; i<5u; ++i)
    {
        float offset = (i&1u) ? radius : -radius;
        float3 p = eye;
        if (i) p.xy += i <= 2u ? float2(offset,0) : float2(0,offset);
        if (WaterColumnCovered(p,depth)) ++covered;
        if (covered >= 3u) return WaterOverhead;
        if (i+1u-covered >= 3u) break;
    }
    return CameraSubmerged;
}

bool IntersectWater(RayDesc ray, out float distanceHit)
{
    distanceHit = ray.TMax;
    if (!waterFlags || !(giMode & RasterIndependent) || abs(ray.Direction.z)<1e-5) return false;
    bool exiting = ray.Direction.z>0.0;
    float local = exiting ? LocalWater(ray.Origin.xy) : 0.0;
    if (exiting && ray.Origin.z >= local) return false;
    uint farCount = clamp(waterLevelCount,1u,16u);
    [loop] for (uint i=0u;i<farCount+min(detailLevelCount,16u);++i)
    {
        uint j = i >= farCount ? i-farCount : i;
        float z = i >= farCount ? detailLevels[j>>2u][j&3u] :
            (waterLevelCount ? waterLevels[j>>2u][j&3u] : 0.0);
        if (i == farCount && z == 0.0 && (!waterLevelCount || waterLevels[0].x == 0.0)) continue;
        float t = (z-ray.Origin.z)/ray.Direction.z;
        if (t <= ray.TMin || t >= distanceHit || (exiting && local != z)) continue;
        if (LocalWater(ray.Origin.xy+t*ray.Direction.xy) == z) distanceHit = t;
    }
    return distanceHit < ray.TMax;
}

bool SupportsFaceCache(HitInfo hit)
{
    return (giMode & RasterBounceCache) && !hit.dynamic && !hit.vehicleOwner && !hit.foliage &&
        !hit.customPbr && !hit.ticker && !hit.emissionChanged && !(hit.family & 2048u) &&
        hit.roughness >= 0.45 && hit.metallic <= 0.05 && hit.specular <= 0.08;
}

#include "dxrcameradetail.hlsli"

[numthreads(8,8,1)]
void ResolveVisibility(uint3 tid : SV_DispatchThreadID)
{
    uint2 p = tid.xy;
    if (any(p >= renderSize)) return;
    // Age-stamped banks need clearing only across a discontinuity. No
    // readers run until this dispatch completes, including on tiny targets.
    if ((giMode & RasterWorldCache) && !(giMode & RasterHistoryValid))
        for (uint j = p.y*renderSize.x+p.x; j<WorldCacheBytes/16u+(CameraStudyEnabled(StudyStorage) ? StudyBytes/16u : 0u); j+=renderSize.x*renderSize.y)
            worldBounce[j] = uint4(0u,0u,0u,frame-8u);
    if ((giMode & RasterCompact) && p.x == 0u && p.y == 0u)
    {
        [unroll] for (uint j=0u;j<3u;++j)
        {
            uint init = j ? 1u : 0u;
            firstArgs[j] = init;
            firstArgs[3u+j] = init;
            secondArgs[j] = init;
            thirdArgs[j] = init;
        }
        rasterCounts[22u] = 0u;
        rasterCounts[23u] = 0u;
        rasterCounts[29u] = 0u;
        rasterCounts[33u] = 0u;
    }
    if (parity >= 21u && p.x == 0u && p.y == 0u)
    {
        // Batch zero also serves inline indirect dispatches. Clear the
        // additional argument records before any producer appends jobs.
        uint batches = splitOptions.x ? (renderSize.x*renderSize.y-1u)/splitOptions.w+1u : 1u;
        [loop] for (uint b=0u; b<batches; ++b)
        {
            uint cursor = b*HitCounters;
            if (splitOptions.x & 1u)
            {
                rasterCounts[SolarJobs+cursor] = 0u;
                solarArgs[3u*b] = 0u;
                solarArgs[3u*b+1u] = 1u;
                solarArgs[3u*b+2u] = 1u;
            }
            if (splitOptions.x & 8u)
            {
                rasterCounts[FirstDiffuseBins+cursor] = 0u;
                rasterCounts[FirstDiffuseBins+cursor+1u] = 0u;
                rasterCounts[FirstGlossyBins+cursor] = 0u;
                rasterCounts[FirstGlossyBins+cursor+1u] = 0u;
                if (b)
                {
                    [unroll] for (uint i=0u; i<6u; ++i)
                        firstArgs[b*6u+i] = (i%3u) ? 1u : 0u;
                }
            }
            if (splitOptions.x & 2u)
            {
                rasterCounts[SecondBins+cursor] = 0u;
                rasterCounts[SecondBins+cursor+1u] = 0u;
                if (b)
                {
                    secondArgs[b*3u] = 0u;
                    secondArgs[b*3u+1u] = 1u;
                    secondArgs[b*3u+2u] = 1u;
                }
            }
            if (splitOptions.x & 4u)
            {
                rasterCounts[FilmBins+cursor] = 0u;
                rasterCounts[FilmBins+cursor+1u] = 0u;
                waterArgs[b*6u+3u] = 0u;
                waterArgs[b*6u+4u] = 1u;
                waterArgs[b*6u+5u] = 1u;
            }
        }
        rasterCounts[WaterJobCount] = 0u;
        rasterCounts[FilmRays] = 0u;
        rasterCounts[FilmFallback] = 0u;
        rasterCounts[FilmCamera] = 0u;
        rasterCounts[FilmEnvironment] = 0u;
        if (hybridInfo.x & HybridFilm)
        {
            rasterCounts[FilmJobs] = 0u;
            waterArgs[3] = 0u;
            waterArgs[4] = 1u;
            waterArgs[5] = 1u;
        }
        float level;
        rasterCounts[CameraWaterState] = ClassifyCameraWater(EyePosition(),level);
        rasterCounts[CameraWaterLevel] = asuint(level);
        if (waterFlags)
        {
            waterArgs[0] = 0u;
            waterArgs[1] = 1u;
            waterArgs[2] = 1u;
        }
    }
    if ((giMode & RasterPostFx) && p.x == 0u && p.y == 0u)
    {
        rasterCounts[24u] = 0u;
        rasterCounts[25u] = 0u;
    }
    RayDesc ray = CameraSegment(p);
    float4 guide = 0.0;
    float waterT = 0.0;
    bool covered = false;
    if (giMode & RasterIndependent) covered = IntersectWater(ray,waterT);
    else if (waterFlags && parity != 15u)
    {
        guide = waterGuide[p];
        waterT = guide.z/max(1e-6,dot(worldToClip[3].xyz,ray.Direction));
        covered = waterT > ray.TMin && waterT < ray.TMax && all(isfinite(guide));
    }
    if (covered) ray.TMax = waterT;
    HitInfo hit;
    // Independent cameras have no game depth to repair visibility. Query
    // the same acceleration structure and alpha rules as TraceScene.
    bool solid;
    uint face = 0u, resolvedId = 0u;
    [branch] if ((giMode & RasterIndependent) && !(giMode & RasterPrimary) && (parity == 21u || parity == 22u))
    {
        SurfaceHit primary;
        float3x4 transform;
        solid = IntersectMaterial(ray,RAY_FLAG_NONE,false,false,primary,transform,CameraMask);
        hit = (HitInfo)0;
        if (solid)
        {
            resolvedId = primary.instanceId;
            solid = EvaluateSurface(ray,false,primary,transform,hit);
            if (solid && SupportsFaceCache(hit)) face = RasterFace(primary);
        }
    }
    else
    {
        solid = RasterHit(rasterVisibility[p],ray,hit,face,resolvedId);
        if (!solid || !(giMode & RasterPrimary) || !SupportsFaceCache(hit)) face = 0u;
    }
    // Camera hits before host layers and water. Same groups for ray and
    // raster primaries, including the actual surface behind a cutout.
    if (solid && (hybridInfo.x & HybridCensus))
    {
        uint kind=(instanceMeta.Load(resolvedId*MetaStride+MetaAlbedoAndFlags)>>24u)&15u;
        uint groupId=kind ? firstbithigh(kind) : 4u;
        [unroll] for (uint g=0u;g<5u;++g)
            if (groupId==g) FrameEvent(112u+256u*8u+25u+g);
    }
    if (solid && ((p.x+17u*p.y+frame)&31u)==0u && rasterCounts[GeometryHeader])
        ReportGeometry(hit.meshKey,0u);
    // Optional rasterized cutouts supply subpixel detail from the host.
    // Test the same camera segment against opaque geometry and water.
    bool layerHit = false;
    [branch] if (giMode & RasterCoverageLayer)
    {
        float4 data = gbufferNormal[p];
        uint2 bytes = uint2(round(saturate(data.rg)*255.0));
        uint code = bytes.x | (bytes.y<<8u);
        if (code)
        {
            ProfileEvent(88u);
            bool layerValid;
            float t = length(RelativeWorldAt(int2(p),layerValid));
            if (layerValid && t >= ray.TMin && t < ray.TMax && (!solid || t < hit.t+0.01))
            {
                hit = (HitInfo)0;
                hit.t = t;
                float3 pigment = float3(code>>11u,(code>>5u)&63u,code&31u)/float3(31,63,31);
                hit.albedo = pigment*pigment;
                hit.worldNormal = UnpackOctNormal(data.ba*2.0-1.0);
                hit.frontFace = dot(hit.worldNormal,ray.Direction)<0.0;
                hit.dynamic = true;
                hit.family = coverageFamily & (1024u | 16384u | 32768u | 65536u);
                hit.foliage = (hit.family & (1024u | 65536u)) != 0u;
                hit.roughness = coverageRoughness > 0.0 ? coverageRoughness : 0.5;
                hit.specular = coverageSpecular > 0.0 ? coverageSpecular : 0.04;
                face = 0u;
                solid = true;
                layerHit = true;
                ProfileEvent(89u);
            }
        }
    }
    bool water = covered && !solid;
    bool valid = false;
    float reference = 0.0;
    if (!(giMode & RasterIndependent)) reference = length(RelativeWorldAt(int2(p),valid));
    float tolerance = max(0.05,0.005*reference);
    uint status = water ? 6u : !valid ? (solid ? 5u : 0u) : !solid ? 2u :
        hit.t > reference+tolerance ? 3u : hit.t < reference-tolerance ? 4u : 1u;
    [unroll] for (uint j=1u; j<=6u; ++j) if (status == j) RasterCount(j);
    // Compare the same camera ray with the TLAS in depth view. Sample at
    // most 128x128 pixels, so two 16-bit counters fit in each unused GI word.
    // Only classify discrepancies where the TLAS agrees with game depth.
    [branch] if (parity == 16u && valid && !water && status != 1u)
    {
        uint2 stride = (renderSize+127u)/128u;
        if (all(p % stride == stride/2u))
        {
            SurfaceHit probe;
            float3x4 transform;
            bool found = IntersectMaterial(ray,RAY_FLAG_NONE,false,false,probe,transform,CameraMask);
            bool confirmed = found && abs(probe.t-reference) <= tolerance;
            InterlockedAdd(rasterCounts[12],1u + (confirmed ? 65536u : 0u));
            if (confirmed)
            {
                uint4 raw = rasterVisibility[p];
                uint instanceKey = raw.x & 65535u;
                bool sameFace = instanceKey == probe.instanceId+1u && raw.y == probe.primitiveId;
                // Separate empty visibility from a depth or material rejection
                // of the very triangle that the ray found.
                InterlockedAdd(rasterCounts[13],!instanceKey ? 1u : (sameFace ? 65536u : 0u));
            }
        }
    }
    // In depth view preserve the nearest gap and the nearest surface hidden
    // by missing foreground geometry. Priority is inverse distance in cm.
    if (parity == 16u && (status == 2u || status == 3u))
    {
        uint2 location = min(511u,p*512u/renderSize);
        uint priority = 16383u-min(16382u,uint(reference*100.0));
        uint code = (priority<<18u) | (location.y<<9u) | location.x;
        if (status == 2u) InterlockedMax(rasterCounts[14],code);
        else InterlockedMax(rasterCounts[15],code);
    }
    RasterSurface s = (RasterSurface)0;
    if (water)
    {
        hit = (HitInfo)0;
        hit.t = waterT;
        float3 waterPos = ray.Origin + waterT * ray.Direction;
        float2 wake, ripple;
        hit.worldNormal = SurfaceWaveNormal(guide.xy,waterPos,wake,ripple);
        float side = ray.Direction.z > 0.0 ? -1.0 : 1.0;
        hit.worldNormal *= side;
        if (dot(hit.worldNormal,ray.Direction) >= 0.0 || reflect(ray.Direction,hit.worldNormal).z*side <= 0.0)
            hit.worldNormal = float3(0,0,side);
        hit.specular = 0.0204;
        hit.roughness = 0.045;
        // Shoreline foam where seabed or seawall is within 0.55 m below water surface.
        RayDesc bedRay;
        bedRay.Origin = waterPos - float3(0,0,0.03);
        bedRay.Direction = float3(0,0,-1);
        bedRay.TMin = 0.02;
        bedRay.TMax = 0.55;
        float bedDepth;
        if ((giMode & RasterIndependent) && TraceDistance(bedRay,bedDepth))
        {
            float foamWave = 0.5 + 0.5 * sin(waterPos.x * 2.1 + waterPos.y * 1.7 + waterTime * 2.4);
            float foam = (1.0-smoothstep(0.05,0.55,bedDepth))*(0.28+0.35*foamWave);
            hit.albedo = float3(0.68, 0.74, 0.78) * foam;
            hit.roughness = lerp(0.045, 0.38, foam);
        }
        hit.dynamic = true;
    }
    // Keep sheltered surfaces under bridges, roofs and tunnels dry when raining.
    if ((giMode & RasterIndependent) && solid && !water && !hit.dry && !hit.dynamic &&
        ((wetness > 0.1 && hit.worldNormal.z > 0.65 && hit.roughness < 0.38) || PuddleReceiver(hit)))
    {
        float3 wp = ray.Origin + hit.t * ray.Direction + hit.worldNormal * 0.12;
        if (interiorFactor > 0.5 || (!hit.checkedShelter && TraceShadowAny(wp, float3(0, 0, 1), 45.0)))
        {
            hit.dry = true;
            hit.roughness = max(hit.roughness, 0.58);
            hit.specular = min(hit.specular, 0.045);
        }
    }
    float2 currentUV = (float2(p)+0.5-jitter)/float2(renderSize);
    float4 skyPrev = mul(relativeWorldToPreviousClip,float4(ray.Direction,0));
    float2 velocity = skyPrev.w > 0.01 ? skyPrev.xy/skyPrev.w*float2(0.5,-0.5)+0.5-currentUV : 0.0;
    float deviceDepth = 1.0;
    if (solid || water)
    {
        bool moving = hit.dynamic || hit.vehicleOwner != 0u;
        [branch] if (!water && !layerHit && (giMode & RasterDecalLayer))
        {
            float4 mark = gbufferDiffuse[p];
            // Zero-coverage RGB is a native material override. Only
            // opted-in receivers can consume it, before packing the hit.
            bool nativeColour = (hit.family & 4u) && any(mark.rgb > 0.0);
            if (mark.a > 0.0 || nativeColour)
            {
                ProfileEvent(90u);
                bool layerValid;
                float3 receiver = RelativeWorldAt(int2(p),layerValid);
                float separation = abs(length(receiver)-hit.t)*max(0.25,abs(dot(hit.worldNormal,ray.Direction)));
                if (layerValid && separation <= clamp(0.002*hit.t,0.035,0.15))
                {
                    ProfileEvent(91u);
                    if (nativeColour) ProfileEvent(92u);
                    hit.albedo = nativeColour ? mark.rgb : hit.albedo*(1.0-mark.a)+mark.rgb;
                    // A resolved gloss map carries the changing wet surface
                    // of a projected layer, including its partially dry edge.
                    float roughness = max(hit.roughness,0.55);
                    if (giMode & RasterDecalGloss)
                    {
                        float gloss = saturate(gbufferSpecular[p].g);
                        roughness = lerp(0.75,0.18,gloss);
                        hit.specular = lerp(hit.specular,0.04,mark.a);
                    }
                    hit.roughness = lerp(hit.roughness,roughness,mark.a);
                    hit.metallic *= 1.0-mark.a;
                    hit.coatStrength *= 1.0-mark.a;
                    if (mark.a >= 0.5) hit.flakes = 0u;
                    face = 0u;
                }
            }
        }
        if ((giMode & RasterIndependent) && !water && parity >= 21u)
        {
            float3 pos = ray.Origin+ray.Direction*hit.t;
            float coverage = ApplyPuddle(hit,pos);
            ApplyMicroDetail(hit,pos,coverage);
        }
        PackRasterMaterial(hit,water,moving,s);
        // Debug only. Carry four bits in the two least significant bits of
        // each 16-bit oct component. Leave depth, panes and history keys intact.
        if (qualityFlags & 0x80000000u)
            s.geometry.y = (s.geometry.y & 0xfffcfffcu) | (hit.detailCode & 3u) | ((hit.detailCode >> 2u) << 16u);
        float4 old = mul(relativeWorldToPreviousClip,float4(ray.Direction*hit.t+hit.motion.xyz,1));
        uint identity = moving ? (hit.vehicleOwner ? hit.vehicleOwner : hit.historyOwner) : face;
        s.material.zw = uint2(identity,f32tof16(old.w));
        float2 oldUV = old.xy/max(0.01,old.w)*float2(0.5,-0.5)+0.5;
        float z = hit.t*dot(worldToClip[3].xyz,ray.Direction);
        deviceDepth = saturate(farClip*(z-nearClip)/max(1e-6,z*(farClip-nearClip)));
        velocity = old.w > 0.01 ? oldUV-currentUV : 0.0;
        if (layerHit && (giMode & RasterLayerMotion)) velocity = receiverMotion[p];
    }
    velocity = all(isfinite(velocity)) ? clamp(velocity,-1.0,1.0) : 0.0;
    s.panes.x = status;
    // Only repair genuinely missing sky/far-distance geometry (status == 2).
    // Repairing status == 3 overlays the host's live dynamic pose on top of the
    // 1-frame-lagged TLAS pose, causing double silhouettes and black dotted trails.
    bool repair = parity >= 21u && (giMode & RasterRepair) && status == 2u;
    if (parity >= 21u && !repair)
    {
        VehiclePane pane;
        float3 tint = TracePanes(ray,(solid || water) ? hit.t : ray.TMax,8u | StorefrontMask,true,pane,true);
        // No interface needs this word on a clear camera segment.
        s.panes = uint2(0x3fffffffu,solid && !water ? hit.faceOct : 0u);
        if (pane.t > 0.0)
        {
            s.panes = PackPane(tint,pane);
            uint code = (asuint(pane.t)+1024u)>>11u;
            s.material.w |= code<<16u;
            s.material.x |= ((code>>16u)<<30u) | (uint(round(sqrt(saturate(pane.weight))*1023.0))<<20u);
            s.panes.x |= (code>>18u)<<30u;
            // A single output vector represents both layers. Preserve
            // background motion in proportion to transmitted light.
            float foreground = pane.weight + RadiancePeak(pane.diffuse);
            if (pane.motion.w > 0.0 && foreground > 0.002)
            {
                float4 prev = mul(relativeWorldToPreviousClip,float4(ray.Direction*pane.t+pane.motion.xyz,1));
                if (prev.w > 0.01 && all(isfinite(prev)))
                {
                    float2 paneVelocity = prev.xy/prev.w*float2(0.5,-0.5)+0.5-currentUV;
                    float share = foreground/max(0.001,foreground+dot(tint,float3(0.2126,0.7152,0.0722)));
                    velocity = lerp(velocity,clamp(paneVelocity,-1.0,1.0),saturate(share));
                }
            }
        }
    }
    rasterDepth[p] = deviceDepth;
    rasterMotion[p] = velocity;
    // The host may still have the nearer surface while mesh streaming catches up.
    if (repair)
    {
        s.material.y |= 1u<<31;
        rasterDepth[p] = depthTex[p];
        float2 gameMotion = receiverMotion[p];
        rasterMotion[p] = all(isfinite(gameMotion)) ? clamp(gameMotion,-1.0,1.0) : 0.0;
    }
    rasterSurfaces[p.y*renderSize.x+p.x] = s;
    if (CameraOutput())
        WriteCameraOutput(p,CameraOutput() == CameraMaterial && solid ?
            float3(hit.roughness,hit.metallic,hit.specular) : 0.0);
    if (giMode & RasterExportGuides)
    {
        if (solid || water)
        {
            float3 f0 = lerp(hit.specular.xxx,saturate(hit.albedo),hit.metallic);
            rasterDiffuseAlbedo[p] = float4(saturate(hit.albedo)*(1.0-hit.metallic),1.0);
            if (hit.family & 2048u)
            {
                float film = CoatFresnel(hit,1.0);
                f0 = film + f0*(1.0-film)*(1.0-film);
            }
            rasterSpecularAlbedo[p] = float4(f0,1.0);
            rasterNormalRoughness[p] = float4(hit.worldNormal,SpecularRoughness(hit));
        }
        else
        {
            rasterDiffuseAlbedo[p] = 0.0;
            rasterSpecularAlbedo[p] = 0.0;
            rasterNormalRoughness[p] = 0.0;
        }
    }
}

HitInfo RasterMaterial(RasterSurface s)
{
    HitInfo h = (HitInfo)0;
    h.t = asfloat(s.geometry.x);
    h.worldNormal = UnpackOctUint(s.geometry.y);
    if (RasterPaneDistance(s) == 0.0) h.faceOct = s.panes.y;
    float2 bs = UnpackHalf2(s.geometry.w);
    h.albedo = float3(UnpackHalf2(s.geometry.z),bs.x);
    h.specular = bs.y;
    float2 rm = RasterRoughMetal(s);
    h.roughness = rm.x;
    h.metallic = rm.y;
    uint bits = s.material.y;
    h.dry = (bits & 256u) != 0u;
    h.family = (bits & 0xfffe01u) | ((bits & (1u<<25)) ? 256u : 0u);
    h.coatCode = (bits>>1u)&31u;
    if (bits & 2048u)
    {
        h.specular = float((s.geometry.w>>16u)&1023u)/1023.0;
        h.coatStrength = float(s.geometry.w>>26u)/31.0;
    }
    h.flakes = (bits>>6u)&3u;
    h.dynamic = (bits & (1u<<24)) != 0u;
    h.ticker = (bits & (1u<<25)) != 0u;
    h.customPbr = (bits & (1u<<26)) != 0u;
    h.foliage = (bits & (1u<<27)) != 0u;
    h.frontFace = (bits & (1u<<29)) != 0u;
    h.staticBuilding = (bits & (1u<<30)) != 0u;
    h.vehicleOwner = (s.material.x & (1u<<19u)) ? s.material.z : 0u;
    h.historyOwner = h.dynamic ? s.material.z : 0u;
    return h;
}

// Universal PBR surface predicates for the independent DX12 camera pipeline.
bool SurfaceIsStaticMatte(HitInfo h)
{
    return !h.dynamic && !h.ticker && !h.emissionChanged && !h.foliage &&
        h.metallic <= 0.1 && h.roughness >= 0.5;
}

bool OrdinaryDiffuseReceiver(HitInfo h)
{
    return (hybridInfo.x & HybridGI) && h.staticBuilding && !h.dynamic && !h.ticker && !h.emissionChanged &&
        !h.foliage && !h.vehicleOwner && !h.coatCode && !h.flakes && !h.customPbr &&
        !(h.family & (1u|512u|2048u|4096u|16384u)) && h.roughness >= 0.449 &&
        h.metallic <= 0.01 && h.specular <= 0.05 && (h.dry || wetness <= 0.05);
}

// Only rough, uncoated dielectrics have a sufficiently broad reflection
// to use the environment lobe. Keep wet roads and authored PBR on DXR.
bool BroadDielectric(HitInfo h, float minimumRoughness = 0.72)
{
    return SurfaceIsStaticMatte(h) && !h.customPbr &&
        !h.vehicleOwner && !h.coatCode && !h.flakes && !(h.family & (1u|2048u|4096u|16384u)) &&
        h.roughness >= minimumRoughness && h.specular <= 0.08 && (h.dry || wetness <= 0.05);
}

bool HybridMatte(HitInfo h)
{
    return ((hybridInfo.x & HybridGI) && BroadDielectric(h)) ||
        ((hybridInfo.x & HybridDiffuseRate) && (hybridInfo.x & HybridFullPressure) && OrdinaryDiffuseReceiver(h) && h.roughness >= 0.65);
}

float CameraAmbientWeight(HitInfo h)
{
    if (parity == 22u) return 0.0;
    // The host hemisphere carries baked room light. Fade distant matte
    // surfaces into that estimate before removing their continuation.
    // Use this same split at the primary, the BSDF and the screen cache.
    float weight = (hybridInfo.x & HybridGI) ? lerp(0.35,0.65,saturate(interiorFactor)) : 0.65;
    if (CameraLoad() >= 5u && (hybridInfo.x & HybridDiffuseRate) && HybridMatte(h))
    {
        float endDistance = 84.0 - 12.0*float(CameraLoad()-5u);
        weight = lerp(weight,1.0,smoothstep(0.6*endDistance,endDistance,h.t));
    }
    return weight;
}

bool SurfaceSupportsHistoryReuse(HitInfo h)
{
    return !h.dynamic && !h.foliage && !h.ticker && !h.coatCode && !h.flakes && h.roughness >= 0.35;
}

float SkyHash(float2 p)
{
    float3 p3 = frac(float3(p.xyx)*0.1031);
    p3 += dot(p3,p3.yzx+33.33);
    return frac((p3.x+p3.y)*p3.z);
}

float SkyNoise(float2 p)
{
    float2 i = floor(p);
    float2 f = frac(p);
    float2 u = f*f*(3.0-2.0*f);
    return lerp(lerp(SkyHash(i),SkyHash(i+float2(1,0)),u.x),
                lerp(SkyHash(i+float2(0,1)),SkyHash(i+float2(1,1)),u.x),u.y);
}

float SkyFbm(float2 p)
{
    float sum = 0.0, amp = 0.5;
    const float2x2 rot = float2x2(0.8,0.6,-0.6,0.8);
    [unroll] for (uint k=0u; k<4u; ++k)
    {
        sum += amp*SkyNoise(p);
        p = mul(rot,p)*2.03+float2(13.7,7.3);
        amp *= 0.5;
    }
    return sum;
}

// Tileable 3D hash for precomputed Perlin-Worley cloud volumes.
float3 CloudHash3(float3 p, float period)
{
    p = fmod(fmod(p, period) + period, period);
    float3 q = float3(dot(p, float3(127.1, 311.7, 74.7)),
                      dot(p, float3(269.5, 183.3, 246.1)),
                      dot(p, float3(113.5, 271.9, 124.6)));
    return frac(sin(q) * 43758.5453123);
}

float CloudWorley3D(float3 uvw, float freq)
{
    float3 p = uvw * freq;
    float3 id = floor(p);
    float3 f = frac(p);
    float minD = 1.0;
    [unroll] for (int z = -1; z <= 1; ++z)
    [unroll] for (int y = -1; y <= 1; ++y)
    [unroll] for (int x = -1; x <= 1; ++x)
    {
        float3 o = float3(x, y, z);
        float3 rnd = CloudHash3(id + o, freq);
        float3 diff = o + rnd - f;
        minD = min(minD, dot(diff, diff));
    }
    return 1.0 - saturate(sqrt(minD));
}

float CloudPerlin3D(float3 uvw, float freq)
{
    float3 p = uvw * freq;
    float3 i = floor(p);
    float3 f = frac(p);
    float3 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
    float n000 = dot(CloudHash3(i + float3(0,0,0), freq) * 2.0 - 1.0, f - float3(0,0,0));
    float n100 = dot(CloudHash3(i + float3(1,0,0), freq) * 2.0 - 1.0, f - float3(1,0,0));
    float n010 = dot(CloudHash3(i + float3(0,1,0), freq) * 2.0 - 1.0, f - float3(0,1,0));
    float n110 = dot(CloudHash3(i + float3(1,1,0), freq) * 2.0 - 1.0, f - float3(1,1,0));
    float n001 = dot(CloudHash3(i + float3(0,0,1), freq) * 2.0 - 1.0, f - float3(0,0,1));
    float n101 = dot(CloudHash3(i + float3(1,0,1), freq) * 2.0 - 1.0, f - float3(1,0,1));
    float n011 = dot(CloudHash3(i + float3(0,1,1), freq) * 2.0 - 1.0, f - float3(0,1,1));
    float n111 = dot(CloudHash3(i + float3(1,1,1), freq) * 2.0 - 1.0, f - float3(1,1,1));
    float nx0 = lerp(lerp(n000, n100, u.x), lerp(n010, n110, u.x), u.y);
    float nx1 = lerp(lerp(n001, n101, u.x), lerp(n011, n111, u.x), u.y);
    return saturate(lerp(nx0, nx1, u.z) * 0.5 + 0.5);
}

// Hillaire Sky-Atmosphere physical constants (Earth radius 6360 km, atmosphere top 6460 km).
static const float AtmoBottomR = 6360.0;
static const float AtmoTopR = 6460.0;
static const float3 AtmoRayleighS = float3(0.005802, 0.013558, 0.033100);
static const float3 AtmoOzoneAbs = float3(0.000650, 0.001881, 0.000085);
static const float AtmoMieS = 0.003996;
static const float AtmoMieExt = 0.004440;

float AtmoSphereHit(float r, float mu, float targetR)
{
    float d = r * r * (mu * mu - 1.0) + targetR * targetR;
    return d < 0.0 ? 0.0 : max(0.0, -r * mu + sqrt(d));
}

float3 AtmoExtinction(float altKm)
{
    float dR = exp(-altKm / 8.0);
    float dM = exp(-altKm / 1.2);
    float dO = max(0.0, 1.0 - abs(altKm - 25.0) / 15.0);
    return AtmoRayleighS * dR + AtmoMieExt * dM + AtmoOzoneAbs * dO;
}

float3 SampleAtmoTransmittance(float altKm, float cosTheta)
{
    float u = clamp(cosTheta * 0.5 + 0.5, 0.5 / 64.0, 1.0 - 0.5 / 64.0);
    float v = clamp(sqrt(saturate(altKm / (AtmoTopR - AtmoBottomR))), 0.5 / 64.0, 1.0 - 0.5 / 64.0);
    return skyTransmittanceLut.SampleLevel(linearSampler, float2(u, v), 0.0).rgb;
}

// One-time GPU compute pass: builds 64^3 Perlin-Worley base volume, 32^3 Worley detail volume,
// and 64x64 Hillaire Sky-Atmosphere transmittance LUT.
[numthreads(4,4,4)]
void BuildCloudVolume(uint3 tid : SV_DispatchThreadID)
{
    if (all(tid < 64u))
    {
        float3 uvw = (float3(tid) + 0.5) / 64.0;
        float perlin = CloudPerlin3D(uvw, 4.0) * 0.6 + CloudPerlin3D(uvw, 8.0) * 0.3 + CloudPerlin3D(uvw, 16.0) * 0.1;
        float w1 = CloudWorley3D(uvw, 4.0);
        float w2 = CloudWorley3D(uvw, 8.0);
        float w3 = CloudWorley3D(uvw, 16.0);
        float pw = saturate(lerp(perlin, w1, 0.55));
        cloudBaseVolUav[tid] = float4(pw, w1, w2, w3);
    }
    if (all(tid < 32u))
    {
        float3 uvw = (float3(tid) + 0.5) / 32.0;
        float d1 = CloudWorley3D(uvw, 4.0);
        float d2 = CloudWorley3D(uvw, 8.0);
        float d3 = CloudWorley3D(uvw, 16.0);
        float curl = CloudPerlin3D(uvw, 6.0);
        cloudDetailVolUav[tid] = float4(d1, d2, d3, curl);
    }
    if (tid.z == 0u && all(tid.xy < 64u))
    {
        float2 uv = (float2(tid.xy) + 0.5) / 64.0;
        float cosTheta = uv.x * 2.0 - 1.0;
        float altKm = uv.y * uv.y * (AtmoTopR - AtmoBottomR);
        float r = AtmoBottomR + altKm;
        float len = AtmoSphereHit(r, cosTheta, AtmoTopR);
        float dt = len / 24.0;
        float3 opticalDepth = 0.0;
        [unroll] for (uint k = 0u; k < 24u; ++k)
        {
            float t = (float(k) + 0.5) * dt;
            float rk = sqrt(r * r + t * t + 2.0 * r * t * cosTheta);
            opticalDepth += AtmoExtinction(max(0.0, rk - AtmoBottomR)) * dt;
        }
        skyTransmittanceLutUav[tid.xy] = float4(exp(-opticalDepth), 1.0);
    }
}

float3 HillaireSkyScattering(float3 dir, float3 sunDir)
{
    float r = AtmoBottomR + max(0.05, EyePosition().z * 0.001);
    float mu = max(dir.z, 0.002);
    float len = AtmoSphereHit(r, mu, AtmoTopR);
    float dt = len / 8.0;
    float cosTheta = dot(dir, sunDir);
    float phaseR = (3.0 / (16.0 * 3.14159265)) * (1.0 + cosTheta * cosTheta);
    float g = 0.76;
    float phaseM = (3.0 / (8.0 * 3.14159265)) * ((1.0 - g * g) * (1.0 + cosTheta * cosTheta)) /
        max((2.0 + g * g) * pow(max(1.0 + g * g - 2.0 * g * cosTheta, 1e-4), 1.5), 1e-4);
    float3 trans = 1.0;
    float3 lum = 0.0;
    [unroll] for (uint i = 0u; i < 8u; ++i)
    {
        float t = (float(i) + 0.5) * dt;
        float rk = sqrt(r * r + t * t + 2.0 * r * t * mu);
        float alt = max(0.0, rk - AtmoBottomR);
        float dR = exp(-alt / 8.0);
        float dM = exp(-alt / 1.2);
        float3 ext = AtmoExtinction(alt);
        float3 stepTrans = exp(-ext * dt);
        float3 sunT = SampleAtmoTransmittance(alt, sunDir.z);
        float3 scat = (AtmoRayleighS * dR * phaseR + AtmoMieS * dM * phaseM) * sunT;
        // Analytical isotropic multi-scattering approximation (Hillaire 2020) keeps blue zenith vibrant at low sun.
        float3 multiScat = AtmoRayleighS * dR * (0.26 + 0.28 * saturate(sunDir.z + 0.25)) +
                           AtmoMieS * dM * (0.05 + 0.08 * saturate(sunDir.z + 0.15));
        lum += trans * (scat + multiScat) * ((1.0 - stepTrans) / max(ext, 1e-6));
        trans *= stepTrans;
    }
    return max(lum, 0.0);
}

float CloudHG(float cosTheta, float g)
{
    float g2 = g * g;
    return (1.0 - g2) / (4.0 * 3.14159265 * pow(max(1.0 + g2 - 2.0 * g * cosTheta, 1e-4), 1.5));
}

float2 CloudShellCross(float a, float dz, float c)
{
    float disc = dz*dz - 4.0*a*c;
    if (disc < 0.0) return float2(1e9, -1e9);
    float q = -0.5*(dz + (dz >= 0.0 ? 1.0 : -1.0)*sqrt(disc));
    float r1 = q / max(a, 1e-12);
    float r2 = c / (abs(q) > 1e-9 ? q : 1e-9);
    return float2(min(r1, r2), max(r1, r2));
}

float CloudDensityVol(float3 p, float baseH, float thick, float cover, float stratus, float windT, bool detail, out float soft)
{
    soft = 0.0;
    float h = (p.z - baseH) / thick;
    if (h <= 0.0 || h >= 1.0) return 0.0;
    // Wind shear leans cumulus tops downwind.
    float3 uvw = float3(p.xy * 0.00026 + float2(0.011, 0.006) * windT + float2(0.14, 0.07) * h, h * 0.85);
    float4 baseSample = cloudBaseVol.SampleLevel(linearSampler, uvw, 0.0);
    float cRaw = baseSample.r * 0.625 + baseSample.g * 0.25 + baseSample.b * 0.125;
    // Expand Perlin-Worley FBM range (~0.30..0.75) to full [0..1] so fair-weather cumulus forms cleanly.
    float c = saturate((cRaw - 0.28) * (1.0 / 0.48));
    // Keep broad variations in overcast skies instead of flattening the
    // lower half of the noise field to the same density.
    c = lerp(c,0.42+0.58*c,stratus);
    float d = saturate((c - (1.0 - cover)) / max(cover, 0.08));
    float curl = max(1.0 - 4.0 * h, 0.0);
    float dome = (h * sqrt(h) * 0.85 + 0.24 * curl * curl) * (1.0 - stratus) * (1.0 - stratus);
    d = saturate((d - dome) / max(1.0 - dome, 0.08)) *
        smoothstep(0.0,0.06,h) * (1.0-smoothstep(0.82,1.0,h));
    if (d <= 0.001) return 0.0;
    if (detail)
    {
        float3 q = p * 0.0012 + float3(0.032, 0.016, 0.010) * windT;
        q.z -= 0.30 * d;
        float4 det = cloudDetailVol.SampleLevel(linearSampler, q, 0.0);
        float wFbm = 1.0 - (det.r * 0.625 + det.g * 0.25 + det.b * 0.125);
        d -= 0.38 * wFbm * wFbm * lerp(0.55, 1.0, h);
        d -= 0.18 * (1.0 - det.r) * saturate(1.0 - h * 7.0);
        if (d <= 0.001) return 0.0;
    }
    soft = d;
    float k = lerp(1.6, 3.4, h);
    d = d * (1.0 + k) / (1.0 + k * d);
    return d * lerp(0.55, 1.0, smoothstep(0.02, 0.20, h));
}

// Universal procedural Rayleigh/Mie sky, moon, 3D Perlin-Worley volumetric cumulus + high Cirrus layer.
float3 EvaluateSkyAndClouds(float3 dir, float jitterPx, uint maxSteps)
{
    float up = saturate(dir.z);
    float daylight = saturate(1.0-nightEmission);
    float storm = saturate(surfaceWetness.w*0.75 + max(0.0,gridOrigin.z-0.65)*1.4);
    float3 zenith = max(skyZenithColor, lerp(float3(0.015,0.025,0.05), float3(0.14,0.36,0.82), daylight));
    float3 horizon = max(skyHorizonColor, lerp(float3(0.03,0.04,0.065), float3(0.42,0.56,0.78), daylight));
    float3 sky = lerp(horizon,zenith,pow(up,0.52));
    if ((giMode & RasterClouds) && daylight > 0.02)
    {
        float3 physSky = HillaireSkyScattering(dir, sunDirection);
        float targetScale = max(RadiancePeak(horizon), 0.55) * 3.2;
        sky = lerp(sky, physSky * targetScale, 0.38 * daylight * (1.0 - storm * 0.55));
    }
    float luma = dot(sky,float3(0.2126,0.7152,0.0722));
    sky = lerp(sky,luma.xxx*(0.68+0.22*(1.0-up)),storm*0.55);

    float sunCos = saturate(dot(dir,sunDirection));
    if (sunIntensity > 0.0)
    {
        float sunVis = lerp(1.0,0.2,storm);
        float mie = pow(sunCos,8.0)*0.45 + pow(sunCos,64.0)*0.65;
        float disc = smoothstep(0.9988,0.9997,sunCos)*8.0*sunVis;
        sky += sunColor*sunIntensity*(mie*sunVis+disc);
    }

    float3 lightDir = sunDirection;
    float3 lightCol = sunColor * sunIntensity;
    if (nightEmission > 0.25 && up > 0.04)
    {
        float3 moonDir = normalize(float3(-sunDirection.x,-sunDirection.y,max(0.35,-sunDirection.z)));
        float moonCos = saturate(dot(dir,moonDir));
        float moonDisc = smoothstep(0.9992,0.9997,moonCos)*2.4;
        float moonHalo = pow(moonCos,48.0)*0.18 + pow(moonCos,8.0)*0.04;
        sky += float3(0.72,0.82,1.0)*(moonDisc+moonHalo)*nightEmission*(1.0-storm*0.75);
        if (nightEmission > 0.5)
        {
            lightDir = moonDir;
            lightCol = float3(0.35, 0.42, 0.62) * nightEmission;
        }
        if (up > 0.08 && storm < 0.7)
        {
            float2 starCell = floor(dir.xy/(dir.z+0.2)*260.0);
            float s = SkyHash(starCell);
            if (s > 0.996)
                sky += float3(0.75,0.82,1.0)*(s-0.996)*250.0*nightEmission*(1.0-storm)*smoothstep(0.08,0.35,up);
        }
    }

    // High-altitude wispy Cirrus layer at 4.5 km (catches warm sunrise/sunset glow above cumulus).
    if ((giMode & RasterClouds) && up > 0.03 && storm < 0.85)
    {
        float2 cirrusUv = (dir.xy / (up + 0.08)) * 0.35 + float2(0.004, 0.002) * waterTime;
        float4 c1 = cloudDetailVol.SampleLevel(linearSampler, float3(cirrusUv * 1.4, 0.25), 0.0);
        float4 c2 = cloudBaseVol.SampleLevel(linearSampler, float3(cirrusUv * 0.55 + c1.rg * 0.12, 0.65), 0.0);
        float cirrus = smoothstep(0.56, 0.88, c2.r * 0.7 + c1.a * 0.3) * smoothstep(0.03, 0.22, up) * (1.0 - storm);
        if (cirrus > 0.005)
        {
            float sunsetWarm = saturate(1.0 - abs(sunDirection.z) * 3.0) * daylight;
            float3 cirrusTint = lerp(horizon * 1.1 + lightCol * 0.35, lightCol * float3(1.15, 0.72, 0.52) + horizon * 0.5, sunsetWarm);
            sky = lerp(sky, cirrusTint, cirrus * 0.42);
        }
    }

    // 3D curved-shell volumetric cumulus raymarcher (adaptive empty-space stepping + dual-lobe HG).
    if ((giMode & RasterClouds) && up > 0.015)
    {
        float cover = clamp(max(gridOrigin.z, surfaceWetness.w * 0.88), 0.40, 0.95);
        float stratus = smoothstep(0.55, 0.92, cover);
        float baseH = 850.0;
        float thick = lerp(1200.0, 800.0, stratus);
        float a = (1.0 - dir.z * dir.z) / (2.0 * 6371000.0);
        float eyeZ = EyePosition().z;
        float2 topS = CloudShellCross(a, dir.z, eyeZ - (baseH + thick));
        float2 baseS = CloudShellCross(a, dir.z, eyeZ - baseH);
        float t0 = max(baseS.y > baseS.x ? baseS.y : 0.0, 0.0);
        float t1 = min(topS.y, 28000.0);
        if (eyeZ > baseH) { t0 = 0.0; t1 = min(topS.y, 28000.0); }
        if (t1 > t0 + 50.0)
        {
            float fineDt = (t1 - t0) / float(maxSteps);
            float t = t0 + fineDt * jitterPx;
            float trans = 1.0;
            float sumSun = 0.0, sumShade = 0.0, sumSilver = 0.0, sumDepth = 0.0;
            float lightCos = dot(dir, lightDir);
            float hgPhase = lerp(CloudHG(lightCos, 0.78), CloudHG(lightCos, -0.35), 0.28) * 3.8;
            float silverPhase = pow(saturate(lightCos), 10.0) * 0.85 + pow(saturate(lightCos), 36.0) * 1.5;
            float powderView = 0.55 * (1.0 - saturate(lightCos) * 0.5);
            float sigma = lerp(0.0085, 0.0135, storm);
            uint emptyStreak = 0u;
            [loop] for (uint si = 0u; si < maxSteps && t < t1 && trans > 0.02; ++si)
            {
                float stepDt = emptyStreak >= 2u ? fineDt * 2.0 : fineDt;
                float3 p = EyePosition() + dir * t;
                p.z += a * t * t; // Same curved height as CloudShellCross.
                float soft;
                float d = CloudDensityVol(p, baseH, thick, cover, stratus, waterTime, emptyStreak < 2u, soft);
                if (d > 0.002)
                {
                    if (emptyStreak >= 2u)
                    {
                        t = max(t0, t - fineDt);
                        emptyStreak = 0u;
                        continue;
                    }
                    emptyStreak = 0u;
                    float lightDepth = 0.0;
                    float lStep = 85.0;
                    float3 q = p;
                    [unroll] for (uint li = 0u; li < 4u; ++li)
                    {
                        q += lightDir * lStep;
                        float uSoft;
                        lightDepth += CloudDensityVol(q, baseH, thick, cover, stratus, waterTime, false, uSoft) * lStep;
                        lStep *= 2.0;
                    }
                    float tau = lightDepth * sigma * 0.40;
                    float multi = dot(exp(-tau * float4(1.0, 0.25, 0.0625, 0.0156)), float4(0.50, 0.25, 0.15, 0.10));
                    float sunLit = lerp(0.18, 1.0, multi);
                    sunLit *= 1.0 - powderView * exp(-110.0 * d * sigma);
                    float h = saturate((p.z - baseH) / thick);
                    float thin = saturate(1.0 - soft);
                    float stepTrans = exp(-d * sigma * fineDt);
                    float w = trans * (1.0 - stepTrans);
                    sumSun += w * sunLit;
                    sumShade += w * (1.0 - sunLit) * (0.60 + 0.65 * sqrt(h));
                    sumSilver += w * sunLit * thin * thin;
                    sumDepth += w * t;
                    trans *= stepTrans;
                }
                else
                {
                    ++emptyStreak;
                }
                t += stepDt;
            }
            float cloudAlpha = (1.0 - trans) * smoothstep(0.015, 0.12, up);
            if (cloudAlpha > 0.002)
            {
                float meanDepth = sumDepth / max(1.0 - trans, 1e-4);
                float stormDim = lerp(1.0, 0.45, storm);
                float3 sunContrib = lightCol * (sumSun * (0.52 + 0.28 * hgPhase) + sumSilver * silverPhase * 0.75) * stormDim;
                float3 shadeContrib = lerp(horizon * 0.55, horizon * 1.15, daylight) * sumShade * stormDim;
                float3 cloudRgb = (sunContrib + shadeContrib) / max(1.0 - trans, 1e-4);
                float haze = exp(-meanDepth * 0.000075);
                cloudRgb = lerp(horizon, cloudRgb, haze);
                sky = lerp(sky, cloudRgb, cloudAlpha);
            }
        }
        if (surfaceWetness.w > 0.7 && gridOrigin.z > 0.85)
        {
            float cycle = floor(waterTime * 0.14);
            float phase = frac(waterTime * 0.14);
            float trigger = SkyHash(float2(cycle, 13.7));
            if (trigger > 0.52 && phase < 0.055)
            {
                float flash = (smoothstep(0.0, 0.008, phase) * smoothstep(0.022, 0.008, phase) +
                               0.75 * smoothstep(0.026, 0.034, phase) * smoothstep(0.055, 0.034, phase));
                float boltAngle = (SkyHash(float2(cycle, 41.3)) * 2.0 - 1.0) * 3.14159265;
                float2 boltDir = float2(cos(boltAngle), sin(boltAngle));
                float align = saturate(dot(normalize(dir.xy + 1e-4), boltDir));
                sky += float3(0.55, 0.72, 1.0) * flash * (0.45 + 1.8 * pow(align, 12.0)) * smoothstep(0.02, 0.25, up);
                float jagged = sin(up * 34.0 + cycle * 7.1) * 0.014 + sin(up * 71.0) * 0.006;
                float boltDist = abs(dot(normalize(dir.xy + 1e-4), float2(-boltDir.y, boltDir.x)) + jagged);
                if (align > 0.85 && boltDist < 0.0045 && up > 0.05 && up < 0.55)
                    sky += float3(1.8, 2.2, 3.2) * flash * smoothstep(0.0045, 0.0008, boltDist);
            }
        }
    }
    if (dir.z < 0.0)
    {
        float3 ground = ambientColor * ambientScale * 0.28 + float3(0.025, 0.03, 0.035);
        sky = lerp(sky, ground, smoothstep(0.0, -0.10, dir.z));
    }
    return max(sky, 0.0);
}

// Periodically refreshed 256x128 sky+clouds equirectangular LUT for instant 3D cloud reflections in cars, windows, and water.
[numthreads(8,8,1)]
void UpdateSkyCloudLut(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= 256u || tid.y >= 128u) return;
    float u = (float(tid.x) + 0.5) / 256.0;
    float v = (float(tid.y) + 0.5) / 128.0;
    float az = (u - 0.5) * 6.28318530718;
    float sinEl = v * v;
    float cosEl = sqrt(max(0.0, 1.0 - sinEl * sinEl));
    float3 dir = float3(cosEl * cos(az), cosEl * sin(az), sinEl);
    float3 col = EvaluateSkyAndClouds(dir, 0.5, 16u);
    skyCloudLutUav[tid.xy] = float4(all(isfinite(col)) ? clamp(col, 0.0, 65504.0) : 0.0, 1.0);
}

bool HasCameraSky(uint2 p)
{
    if (!(giMode & RasterBackground)) return false;
    return depthTex[p] >= 0.99999 && all(isfinite(sceneColor[p].rgb));
}

float4 CloudTap(uint2 p, bool bankB)
{
    float4 value;
    [branch] if (bankB) value = cloudsHistoryB[p];
    else value = cloudsHistoryA[p];
    return value.a > 0.5 && all(isfinite(value.rgb)) ? value : 0.0;
}

// Pixel coordinates include the half-pixel center. RenderClouds traces
// pixel 2*h+1, clamped to the last pixel for an odd viewport dimension.
float4 SampleCloudHistory(float2 pixel, bool previous)
{
    uint2 last = (renderSize-1u) >> 1u;
    float2 hf = (pixel-1.5)*0.5;
    float2 edge = pixel-(float2(renderSize)-0.5)+float2(last);
    hf = clamp(max(hf,edge),0.0,float2(last));
    uint2 a = uint2(hf), b = min(a+1u,last);
    float2 f = hf-float2(a);
    bool bankB = ((frame & 1u) != 0u) != previous;
    float4 row0 = lerp(CloudTap(a,bankB),CloudTap(uint2(b.x,a.y),bankB),f.x);
    float4 row1 = lerp(CloudTap(uint2(a.x,b.y),bankB),CloudTap(b,bankB),f.x);
    float4 value = lerp(row0,row1,f.y);
    // Geometry tiles have zero coverage. Keep the sky bright at silhouettes.
    return value.a > 1e-4 ? float4(value.rgb/value.a,value.a) : 0.0;
}

// Half-res temporally accumulated 24-step volumetric cloud pass (sky pixels only).
[numthreads(8,8,1)]
void RenderClouds(uint3 tid : SV_DispatchThreadID)
{
    uint2 halfSize = (renderSize + 1u) >> 1u;
    uint2 hp = tid.xy;
    if (any(hp >= halfSize)) return;
    uint2 baseP = hp * 2u;
    bool hasSky = false;
    [unroll] for (uint dy = 0u; dy < 2u; ++dy)
    [unroll] for (uint dx = 0u; dx < 2u; ++dx)
    {
        uint2 fp = min(baseP + uint2(dx, dy), renderSize - 1u);
        RasterSurface s = rasterSurfaces[fp.y * renderSize.x + fp.x];
        if (asfloat(s.geometry.x) <= 0.0 && !(s.material.y & (1u << 31)) && !HasCameraSky(fp)) hasSky = true;
    }
    if (!hasSky)
    {
        if (frame & 1u) cloudsHistoryB[hp] = 0.0;
        else cloudsHistoryA[hp] = 0.0;
        return;
    }
    uint2 centerP = min(baseP + uint2(1u, 1u), renderSize - 1u);
    RayDesc ray = CameraSegment(centerP);
    float jitterPx = frac(SkyHash(float2(hp)) + float(frame & 63u) * 0.61803398875);
    float3 fresh = EvaluateSkyAndClouds(ray.Direction, jitterPx, 24u);
    float3 outCol = fresh;
    if ((giMode & RasterHistoryValid) && !(giMode & RasterResetSky))
    {
        float4 skyPrev = mul(relativeWorldToPreviousClip, float4(ray.Direction, 0.0));
        if (skyPrev.w > 0.01)
        {
            float2 prevUv = skyPrev.xy / skyPrev.w * float2(0.5, -0.5) + 0.5;
            if (all(prevUv >= 0.0) && all(prevUv < 1.0))
            {
                float4 prev = SampleCloudHistory(prevUv*float2(renderSize)+previousJitter,true);
                if (prev.a > 0.5)
                {
                    float diff = RadiancePeak(abs(prev.rgb - fresh)) / max(RadiancePeak(fresh), 0.15);
                    float w = lerp(0.84, 0.25, saturate(diff * 1.5));
                    outCol = lerp(fresh, prev.rgb, w);
                }
            }
        }
    }
    float4 packed = float4(all(isfinite(outCol)) ? clamp(outCol, 0.0, 65504.0) : 0.0, 1.0);
    if (frame & 1u) cloudsHistoryB[hp] = packed;
    else cloudsHistoryA[hp] = packed;
}

float3 PrimarySkyRadiance(float3 dir, uint2 pixel)
{
    if (HasCameraSky(pixel)) return clamp(sceneColor[pixel].rgb,0.0,65504.0);
    float3 sky;
    if ((giMode & RasterIndependent) && EnvironmentSky(dir,sky)) return sky;
    if (giMode & RasterClouds)
        return SampleCloudHistory(float2(pixel)+0.5,false).rgb;
    return EvaluateSkyAndClouds(dir, 0.5, 16u);
}

// Depth-tested procedural rain sheets for independent DX12 cameras when raining.
float3 RainStreaks(RayDesc ray, float reach)
{
    if (interiorFactor > 0.5) return 0.0;
    float rainStrength = smoothstep(0.35,0.85,surfaceWetness.w) * (1.0 - interiorFactor);
    if (rainStrength <= 0.0 || abs(ray.Direction.z) > 0.92) return 0.0;
    float horiz = max(length(ray.Direction.xy),1e-3);
    float angle = atan2(ray.Direction.y,ray.Direction.x);
    float3 sum = 0.0;
    static const float layerDist[3] = { 4.5, 10.5, 20.0 };
    static const float layerCols[3] = { 110.0, 210.0, 340.0 };
    static const float layerSpeed[3] = { 16.0, 13.0, 10.5 };
    [unroll] for (uint k=0u; k<3u; ++k)
    {
        float dist = layerDist[k];
        float t = dist/horiz;
        if (reach <= t) continue;
        float3 hitPos = ray.Origin + ray.Direction*t;
        float col = angle * (layerCols[k]/6.2831853) + float(k)*17.3;
        float cid = floor(col);
        float cf = frac(col);
        float h = SkyHash(float2(cid,float(k)*31.7));
        float row = hitPos.z*0.55 + waterTime*layerSpeed[k]*(0.85+0.3*h) + h*53.0;
        float rid = floor(row);
        float rf = frac(row);
        float dropHash = SkyHash(float2(cid,rid+float(k)*97.0));
        if (dropHash > 0.84)
        {
            float width = smoothstep(0.42,0.08,abs(cf-0.5));
            float streak = smoothstep(0.0,0.2,rf)*smoothstep(1.0,0.45,rf);
            float fade = saturate((reach-t)*0.25)*(1.0-0.25*float(k));
            float alpha = width*streak*fade;
            [branch] if (alpha > 0.0)
            {
                SamplingEvent(47u);
                if (!TraceShadowAny(hitPos + float3(0, 0, 0.2), float3(0, 0, 1), 45.0)) sum += alpha;
            }
        }
    }
    float3 rainTint = ambientColor*ambientScale + sunColor*sunIntensity*0.35 + float3(0.08,0.1,0.13);
    return sum*rainTint*(0.28*rainStrength);
}

RWStructuredBuffer<uint> billboardMasks : register(u68);
groupshared uint tileBillboards[64];
groupshared uint tileWords[2];

uint BillboardBase(uint2 tile)
{
    return (tile.y*((renderSize.x+63u)/64u)+tile.x)*64u;
}

// Clip against a conservative cone containing all four corner rays.
float BillboardCone(uint2 first, uint side, out RayDesc axis)
{
    uint2 last = min(first+side-1u,renderSize-1u);
    axis = CameraSegment((first+last)/2u);
    float c = 1.0;
    [unroll] for (uint i=0;i<4;++i)
    {
        RayDesc r = CameraSegment(uint2((i&1u)?first.x:last.x,(i&2u)?first.y:last.y));
        c = min(c,dot(axis.Direction,r.Direction));
    }
    return sqrt(saturate(1.0-c*c))/max(c,0.001)+0.001;
}

bool BillboardVisible(uint id, RayDesc axis, float slope)
{
    SceneBillboard b = sceneBillboards[id];
    if (b.flags & 4096u) return false; // shared triangle storage
    if ((giMode & RasterEffectLayer) && (b.flags & 4u)) return false;
    if ((b.flags & 32u) && !b.textureSlot) return false;
    float3 off = b.position-axis.Origin;
    float t = dot(off,axis.Direction);
    if (t+b.radius <= axis.TMin) return false;
    float3 perp = off-axis.Direction*max(t,0.0);
    float radius = b.radius+max(0.0,t+b.radius)*slope;
    return dot(perp,perp) <= radius*radius;
}

[numthreads(64,1,1)]
void BinBillboards(uint3 gid : SV_GroupID, uint lane : SV_GroupIndex)
{
    RayDesc axis;
    float slope = BillboardCone(gid.xy*64u,64u,axis);
    uint mask = 0u;
    [loop] for (uint i=0u;i<32u;++i)
    {
        uint id = lane*32u+i;
        if (id >= billboardCount) break;
        if (BillboardVisible(id,axis,slope)) mask |= 1u<<i;
    }
    billboardMasks[BillboardBase(gid.xy)+lane] = mask;
}

// Analytic integral of an exponential height profile along the camera
// segment. Use the horizontal limit to avoid cancellation at the horizon.
float CameraHaze(RayDesc ray, float distanceToEye)
{
    if (heightFog.x <= 0.0) return 0.0;
    float depth = heightFog.x * distanceToEye;
    if (heightFog.y == 0.0 && heightFog.z == 1.0) return 1.0-exp(-depth);
    float dz = clamp(heightFog.y * ray.Direction.z * distanceToEye,-60.0,60.0);
    float mean = abs(dz) < 0.001 ? 1.0-0.5*dz : (1.0-exp(-dz))/dz;
    return pow(saturate(1.0-exp(-depth*mean)),heightFog.z);
}

float4 CameraAir(uint2 pixel, RayDesc ray, float reach, bool surface)
{
    float4 air = float4(0,0,0,1);
    if (flags & FlagFog)
    {
        air = FogAt(pixel,reach);
        if ((giMode & RasterIndependent) && gridOrigin.z > 0.15 && sunDirection.z > 0.08 && interiorFactor < 0.5)
        {
            float3 samplePos = ray.Origin + ray.Direction * min(reach,70.0) * 0.55;
            air.rgb *= lerp(0.55,1.25,CloudShadowAt(samplePos));
        }
    }
    if (surface && heightFog.x > 0.0)
    {
        // The local volume already integrated the first part of the ray.
        // Add only missing optical depth behind its direct scattering.
        float extra = max(0.0,CameraHaze(ray,reach)-(1.0-air.a));
        air.rgb += max(0.0,skyHorizonColor)*extra;
        air.a -= extra;
    }
    float weight = surface ? 1.0 : saturate(1.0-ray.Direction.z*4.0);
    return lerp(float4(0,0,0,1),air,weight*(1.0-interiorFactor*0.85));
}

// Universal soft-depth textured billboard renderer for particles/effects in DX12 (tile-culled).
void RenderBillboards(RayDesc ray, float reach, uint2 wordsLeft, uint2 pixel, inout float3 colour)
{
    float3 glow = 0.0;
    float3 blended = 0.0;
    float3 transmission = 1.0;
    // The upload is already in front-to-back order. Walk only nonempty
    // words, then set bits within the word, without truncating crowded tiles.
    uint candidates = 0u, first = 0u;
    [loop] while (candidates || any(wordsLeft))
    {
        if (!any(transmission > 0.0)) break;
        if (!candidates)
        {
            uint halfIndex = wordsLeft.x ? 0u : 1u;
            uint word = 32u*halfIndex + firstbitlow(wordsLeft[halfIndex]);
            wordsLeft[halfIndex] &= wordsLeft[halfIndex]-1u;
            candidates = tileBillboards[word];
            first = word*32u;
        }
        uint id = first+firstbitlow(candidates);
        candidates &= candidates-1u;
        SceneBillboard b = sceneBillboards[id];
        float3 offset = b.position - ray.Origin;
        float t = dot(offset, ray.Direction);
        if (t+b.radius <= ray.TMin || t-b.radius > reach+0.01) continue;
        float3 delta = offset - ray.Direction * t;
        if (dot(delta,delta) > b.radius*b.radius) continue;
        float2 uv = 0.0;
        float4 tint = float4(b.color,abs(b.opacity));
        float4 texel = 1.0;
        float3 surfaceNormal = 0.0;
        if (b.flags & 8192u)
        {
            // Trace the small shared mesh only after rejecting the instance sphere.
            float3x3 basis = float3x3(b.corners[0].offset,b.corners[1].offset,b.corners[2].offset);
            float3 origin = mul(basis,-offset);
            float3 dir = mul(basis,ray.Direction);
            float nearest = reach+0.01;
            bool found = false;
            [loop] for (uint f=0; f<b.colors.y; ++f)
            {
                SceneBillboard face = sceneBillboards[b.colors.x+f];
                float3 a = face.corners[0].offset;
                float3 e1 = face.corners[1].offset-a;
                float3 e2 = face.corners[2].offset-a;
                float3 h = cross(dir,e2);
                float det = dot(e1,h);
                if (abs(det)<1e-8) continue;
                float3 q = cross(origin-a,e1);
                float2 bc = float2(dot(origin-a,h),dot(dir,q))/det;
                float distance = dot(e2,q)/det;
                if (any(bc<0.0) || bc.x+bc.y>1.0 || distance<=ray.TMin || distance>=nearest) continue;
                float2 coords = UnpackHalf2(face.corners[0].uv)*(1.0-bc.x-bc.y) +
                    UnpackHalf2(face.corners[1].uv)*bc.x + UnpackHalf2(face.corners[2].uv)*bc.y;
                float4 sampleValue = b.textureSlot ? SampleTextureRGBA(b.textureSlot,coords) : 1.0;
                if (sampleValue.a<=0.002) continue;
                texel = sampleValue;
                surfaceNormal = normalize(mul(cross(e1,e2),basis))*sign(det);
                found = true;
                nearest = distance;
            }
            if (!found) continue;
            t = nearest;
        }
        else if (b.flags & 8u)
        {
            float3 a = b.corners[0].offset;
            float3 e1 = b.corners[1].offset-a;
            float3 e2 = b.corners[2].offset-a;
            float3 h = cross(ray.Direction,e2);
            float det = dot(e1,h);
            if (abs(det) < 1e-8) continue;
            if (b.flags & 64u) surfaceNormal = normalize(cross(e1,e2))*sign(det);
            float3 origin = -offset-a;
            float3 q = cross(origin,e1);
            float2 bc = float2(dot(origin,h),dot(ray.Direction,q))/det;
            float3 bary = float3(1.0-bc.x-bc.y,bc);
            if (any(bary < 0.0)) continue;
            t = dot(e2,q)/det;
            if (t <= ray.TMin || t > reach+0.01) continue;
            uv = UnpackHalf2(b.corners[0].uv)*bary.x + UnpackHalf2(b.corners[1].uv)*bary.y +
                UnpackHalf2(b.corners[2].uv)*bary.z;
            tint *= UnpackRgba8(b.colors.x)*bary.x + UnpackRgba8(b.colors.y)*bary.y + UnpackRgba8(b.colors.z)*bary.z;
        }
        else
        {
            float3 front = EyePosition() - b.position;
            float frontLen2 = dot(front, front);
            if (frontLen2 < 1e-4) continue;
            front *= rsqrt(frontLen2);
            float denom = dot(front, ray.Direction);
            if (abs(denom) < 1e-4) continue;
            t = dot(front, offset) / denom;
            if (t <= ray.TMin || t >= reach) continue;
            float3 right = normalize(cross(abs(front.z) < 0.99 ? float3(0,0,1) : float3(0,1,0), front));
            float3 up = cross(front, right);
            float3 v = ray.Direction * t - offset;
            float2 halfExt = all(b.size > 0.0) ? b.size : b.radius.xx;
            float2 axis = float2(dot(v,right),dot(v,up));
            float sn, cs;
            sincos(b.rotation,sn,cs);
            float2 coord = float2(cs*axis.x+sn*axis.y,cs*axis.y-sn*axis.x)/halfExt;
            if (any(abs(coord) > 1.0)) continue;
            texel.a = saturate(1.0-dot(coord,coord));
            uv = lerp(b.uvMin,b.uvMax,coord*0.5+0.5);
        }
        if (b.textureSlot && !(b.flags & 8192u)) texel = SampleTextureRGBA(b.textureSlot,uv);
        float alpha = saturate(texel.a*tint.a);
        uint test = (b.flags >> 8u) & 7u;
        if (test)
        {
            uint refValue = b.flags >> 24u;
            uint value = (uint)round(alpha*255.0);
            if (!(test & (value < refValue ? 1u : value == refValue ? 2u : 4u))) continue;
        }
        if (b.flags & 16u)
        {
            transmission *= saturate(tint.rgb*texel.rgb);
            continue;
        }
        const float fade = (b.flags & 1u) ? saturate((reach-t)/max(0.05,b.radius*0.6)) : 1.0;
        alpha *= fade;
        const float weight = (b.flags & 128u) ? fade : alpha;
        if (weight <= 0.002) continue;
        float3 rgb = tint.rgb * texel.rgb;
        if (b.opacity < 0.0)
        {
            if (b.flags & 2u)
            {
                float phase = 0.65 + 0.35 * saturate(dot(ray.Direction, sunDirection));
                float direct = (b.flags & 64u) ? saturate(dot(surfaceNormal,sunDirection)) : 0.45*phase;
                float3 env = ambientColor * ambientScale + sunColor * sunIntensity * direct;
                // Illuminate smoke/exhaust/steam billboards with nearby headlights & streetlamps from sharedLightGrid.
                uint cOff = ClusterOffset(b.position);
                if (cOff)
                {
                    uint base = cOff - 1u;
                    // The legacy grid writes all eight words and has no header.
                    uint header = (disabledOptimizations & 4096u) ? 255u : sharedLightGrid[ClusterHeaders + base / 10u];
                    uint words = header & 255u;
                    float3 localLit = 0.0;
                    uint litCount = 0u;
                    while (words && litCount < 6u)
                    {
                        uint w = firstbitlow(words);
                        words &= words - 1u;
                        uint mask = sharedLightGrid[base + w];
                        while (mask && litCount < 6u)
                        {
                            uint bit = firstbitlow(mask);
                            mask &= mask - 1u;
                            uint index = w*32u+bit;
                            if (index >= lightCount) continue;
                            if (header & DenseCluster) index = lightOrder[index >> 2u][index & 3u];
                            if (index >= lightCount) continue;
                            LocalLight l = lights[index];
                            float3 toL = l.position - b.position;
                            float d2 = dot(toL, toL);
                            float rx = d2 * l.inverseRadius * l.inverseRadius;
                            if (rx >= 1.0) continue;
                            float att = RangeAttenuation(l, 1.0 - rx);
                            float3 lDir = toL * rsqrt(max(d2, 1e-4));
                            float hg = 0.55 + 0.45 * pow(saturate(dot(-ray.Direction, lDir)), 2.0);
                            if (l.flags & LightFlagSpot)
                            {
                                float cone = saturate((dot(-lDir, l.direction) - l.outerCos) / max(0.01, l.innerCos - l.outerCos));
                                att *= cone;
                            }
                            localLit += l.color * (att * hg * 0.65);
                            ++litCount;
                        }
                    }
                    env += localLit;
                }
                rgb *= clamp(env, 0.15, 4.5);
            }
            if (b.flags & 64u)
            {
                float4 air = CameraAir(pixel,ray,t,true);
                rgb = rgb*air.a+air.rgb;
            }
            blended += rgb * (transmission*weight);
            transmission *= (1.0 - alpha);
        }
        else
        {
            if (b.flags & 2048u) rgb *= 1.0-CameraHaze(ray,t)*(1.0-interiorFactor*0.85);
            glow += min(rgb,8.0)*(transmission*weight);
        }
    }
    colour = colour*transmission+blended;
    colour += glow;
}

// The primary hit comes from the G-buffer. Sample one continuation per
// vertex, alternating glossy and cosine lobes with probability compensation.
uint2 RasterSamplePixel(uint2 p)
{
    uint2 base = p & ~1u;
    return base + RasterPhaseOffset(frame,base);
}

bool RasterRepresentative(uint2 p)
{
    return all(p == RasterSamplePixel(p));
}

// Only receivers with a guide can sample a mesh emitter explicitly.
bool HasEmitterGuide(float3 at)
{
    if (!(flags & FlagEmissive) || !(flags & FlagHasEmissive)) return false;
    float2 xy = at.xy-gridOrigin.xy;
    int2 nearCell = int2(floor((xy-64.0)/8.0));
    if (all(nearCell >= 0) && all(nearCell < 32))
    {
        uint tile = nearCell.y*32+nearCell.x;
        if (any(SpatialGuides(tile,at.z))) return true;
        if ((hybridInfo.x & HybridCensus) && any(neeCells[tile])) FrameEvent(103u);
    }
    int2 farCell = int2(floor(xy/24.0));
    if (any(farCell < 0) || any(farCell >= 16)) return false;
    uint i = uint(farCell.y*16+farCell.x);
    return (signMasks[i>>2u][i&3u] & HeightWord(at.z,8u)) != 0u;
}

// Bounce queries see raw direct light. After filtering the film pass may
// also reuse the completed radiance of verified non-film diffuse receivers.
bool CachedRasterEndpoint(RayDesc ray, SurfaceHit surface, out HitInfo hit, out float3 light, bool filtered = false)
{
    hit = (HitInfo)0;
    light = 0.0;
    if (hybridInfo.y & SkipScreenLookup) return false;
    if (!filtered) SamplingEvent(ScreenAttempt);
    uint face = (surface.moving || any(surface.shift != 0.0)) ? 0u : RasterFace(surface);
    if (!face) { if (filtered) SamplingEvent(30u); else ProfileEvent(12u); return false; }
    float3 relative = (ray.Origin-EyePosition())+surface.t*ray.Direction;
    float4 clip = mul(worldToClip,float4(relative,0.0));
    if (!(clip.w > nearClip)) { if (filtered) SamplingEvent(31u); else ProfileEvent(13u); return false; }
    float2 xy = (clip.xy/clip.w*float2(0.5,-0.5)+0.5)*float2(renderSize)+jitter;
    if (any(xy < 0.0) || any(xy >= float2(renderSize))) { if (filtered) SamplingEvent(31u); else ProfileEvent(13u); return false; }
    uint2 pixel = uint2(xy);
    RasterSurface s = rasterSurfaces[pixel.y*renderSize.x+pixel.x];
    if (s.material.z != face || (s.material.y & ((1u<<24u)|(1u<<31u)))) { if (filtered) SamplingEvent(32u); else ProfileEvent(14u); return false; }
    float distanceToEye = length(relative);
    float tolerance = max(0.08, 0.012 * distanceToEye);
    if (abs(asfloat(s.geometry.x)-distanceToEye) > tolerance) { if (filtered) SamplingEvent(33u); else ProfileEvent(15u); return false; }
    float3 n = UnpackOctUint(s.geometry.y);
    float3 towardEye = -relative/max(distanceToEye,1e-5);
    if (dot(n,-ray.Direction) < 0.15 || dot(n,towardEye) < 0.15) { if (filtered) SamplingEvent(34u); else ProfileEvent(16u); return false; }
    HitInfo candidate = RasterMaterial(s);
    bool plain = !filtered && OrdinaryDiffuseReceiver(candidate) && dot(n,towardEye) >= 0.45 &&
        dot(n,-ray.Direction) >= 0.35 && abs(asfloat(s.geometry.x)-distanceToEye) < max(0.02,distanceToEye*0.002);
    if ((!plain && !SurfaceIsStaticMatte(candidate)) || candidate.frontFace != surface.front ||
        candidate.flakes || candidate.coatCode || candidate.customPbr ||
        (candidate.family & (1u|2048u|16384u))) { if (filtered) SamplingEvent(35u); else ProfileEvent(17u); return false; }
    if (filtered)
    {
        // This excludes every possible writer in ShadeRasterFilm. Never
        // sample the foreground film or a surface behind a refracting pane.
        // At nearly coincident view directions a rough paint reflection
        // can also reuse the filtered receiver. Keep metallic, wet and
        // grazing surfaces on the full material path.
        bool aligned = dot(towardEye,-ray.Direction) > 0.98 && dot(n,towardEye) > 0.45 &&
            candidate.roughness >= 0.6 && candidate.specular <= 0.06 && candidate.metallic <= 0.01 &&
            !candidate.vehicleOwner && !(candidate.family & 4096u) && (candidate.dry || wetness <= 0.05);
        [branch] if ((!aligned && !BroadDielectric(candidate)) || (s.material.y & ((1u<<28u)|2048u)) ||
            RasterPaneDistance(s) > 0.0 || abs(asfloat(s.geometry.x)-distanceToEye) > max(0.03,distanceToEye*0.002))
        { SamplingEvent(36u); return false; }
        // Interactive PT admits only nearly coincident view directions on
        // dry, uncoated, broad dielectrics. Reference frames stay inline.
        if (parity==22u && (!aligned || !BroadDielectric(candidate))) { SamplingEvent(36u); return false; }
        hit = candidate;
        hit.t = surface.t;
        hit.meshKey = instanceMeta.Load(surface.instanceId*MetaStride);
        light = litComposite[pixel].rgb;
        if (all(isfinite(light))) { ProfileEvent(56u); return true; }
        SamplingEvent(37u);
        return false;
    }
    // Guided camera lighting is paired with its own continuation. A
    // terminal cache lookup has no such ray and needs the full estimator.
    float3 at = ray.Origin+surface.t*ray.Direction;
    if (HasEmitterGuide(at+RayFace(candidate)*OriginBias(at,surface.t))) { ProfileEvent(18u); return false; }
    float4 primary = litComposite[pixel];
    if (primary.a == 0.0) { ProfileEvent(19u); return false; } // ticker or a surface without a continuation
    // SIGMA applies this term after the bounce passes. Cache users need
    // the unfiltered sun visibility at the sampled primary surface now.
    if (giMode & RasterNrd)
    {
        float4 sun = filterScratch[pixel];
        primary.rgb += sun.rgb*sun.a;
    }

    // Approximate view-independent reflected radiance only on matte surfaces.
    // Restore the ambient fraction replaced by sampled GI in the camera pass.
    hit = candidate;
    hit.t = surface.t;
    float3 f0 = lerp(hit.specular.xxx,saturate(hit.albedo),hit.metallic);
    float3 ambient = hit.albedo*ambientColor*ambientScale*lerp(1.0,0.85,saturate(0.5-0.5*n.z));
    float weight = CameraAmbientWeight(candidate);
    // Hybrid already includes the probe term for nearby primary hits.
    // The matte path already carries its broad environment lobe.
    float3 indirect = ambient*(1.0-weight);
    if (probeHistory && !(qualityFlags & 1u) && surface.t < 36.0 &&
        (parity == 22u || asfloat(s.geometry.x) >= 36.0))
        indirect += ProbeBounceWeight*(1.0-hit.metallic)*saturate(hit.albedo)*CachedBounce(at,n,true);
    light = primary.rgb + indirect*(1.0-f0)*(1.0-hit.metallic);
    if (!HybridMatte(candidate)) light += SurfaceSkySpecular(n,-ray.Direction,hit.roughness,f0);
    return true;
}

#include "dxrendpoint.hlsli"

#include "dxrguiding.hlsli"
#include "dxrbsdf.hlsli"

#include "dxrtail.hlsli"
#include "dxrpathqueue.hlsli"
#include "dxrbouncesignal.hlsli"

float3 WaterInterface(float3 pos, float3 incoming, float3 normal)
{
    bool exiting = normal.z < 0.0;
    float3 reflectedLight = 0.0;
    [loop] for (uint path = 0u; path < 2u; ++path)
    {
        bool transmission = path != 0u;
        bool bedRay = transmission && !exiting;
        RayDesc ray;
        if (bedRay)
            ray = WaterBedRay(pos,incoming,normal);
        else
        {
            ray.Origin = pos+float3(0,0,exiting && !transmission ? -0.045 : 0.045);
            ray.Direction = transmission ? refract(incoming,normal,1.333) : reflect(incoming,normal);
            if (transmission && dot(ray.Direction,ray.Direction) <= 0.01)
                return reflectedLight; // Total internal reflection.
            ray.TMin = 0.05;
            ray.TMax = maxRayDistance;
        }
        float travel;
        uint owner;
        float3 radiance = WaterRayRadiance(ray,pos,normal,bedRay,travel,owner);
        // Only the air segment can see above-water emitters. This is the
        // reflected ray from above and the refracted ray from below.
        if (transmission == exiting)
        {
            float source;
            uint tag;
            float4 emission = ReflectionEmission(ray,travel,source,tag,owner,8u | StorefrontMask);
            radiance = CompositeThroughPanes(ray,travel,8u | StorefrontMask,radiance,emission,source,tag,0.0);
        }
        if (transmission)
        {
            float fresnel = 0.0204+0.9796*pow(1.0-saturate(-dot(incoming,normal)),5.0);
            return lerp(radiance,reflectedLight,fresnel);
        }
        reflectedLight = radiance;
        if (exiting)
        {
            reflectedLight *= PaneTransmission(ray,travel,8u|StorefrontMask);
            reflectedLight = lerp(float3(0.012,0.055,0.065),reflectedLight,exp(-travel*WaterExtinction));
        }
    }
    return reflectedLight;
}

float4 SegmentAir(RayDesc ray, float reach, bool fastDiffuse, bool transmissionOnly = false)
{
    if (!fastDiffuse) return ReflectedAir(ray,reach,transmissionOnly);
    if (!HasSegmentFog(reach)) return float4(0,0,0,1);
    float ext = exp(-min(reach,96.0)*(0.0025+surfaceWetness.w*0.004));
    return float4(ambientColor*ambientScale*((1.0-ext)*0.45),ext);
}

// Both traversals see the same unquantized first-segment spread. WorldMask
// selects the coplanar parent behind camera-only normal detail. Displaced
// pages replace their parent for both masks and cannot reveal the old mesh.
uint BounceGeometryMask(bool firstGlossy, float spread)
{
    if (!firstGlossy || !(rasterCounts[GeometryHeader]&2u)) return WorldMask;
    if (CameraExperiment(RoughParent) && WideGlossyCone(spread,PixelCone()))
    {
        SamplingEvent(RoughParentRay);
        return WorldMask;
    }
    SamplingEvent(DetailedGlossyRay);
    return CameraMask;
}

bool TraceSegment(RayDesc ray, uint k, uint steps, bool glossy, bool specular, float spread, inout float width, float confidence,
    bool reuse, uint2 p, float3 relative, float3 n, inout uint seed, inout float3 throughput,
    inout float3 sum, out HitInfo h, out float reach, GuideDraw guideSample, uint tailReceiver, uint queuedJob = 0u)
{
    float3 priorSum = sum;
    float cosineReach = ray.TMax;
    uint tailInstance = 0u;
    bool found, cached = false;
    float3 light = 0.0;
    h = (HitInfo)0;
#if defined(DXR_SPLIT_SECOND) || defined(DXR_SPLIT_FIRST)
    HitPacket packet = splitHits[queuedJob];
    bool water = (packet.flags & PacketWater)!=0u;
    found = (packet.flags & PacketFound)!=0u;
    if (!found) ray.TMax = packet.distanceHit;
    {
#ifdef DXR_SPLIT_FIRST
        if (!(packet.flags & PacketBent)) packet.shift = 0.0;
#endif
        SurfaceHit endpoint = UnpackSurface(packet);
        float3x4 transform = (float3x4)0;
#else
    float waterDistance;
    bool water = IntersectWater(ray,waterDistance);
    if (water) ray.TMax = waterDistance;
    {
        SurfaceHit endpoint;
        float3x4 transform;
        uint geometryMask = BounceGeometryMask(glossy && k == 0u,spread);
        found = IntersectMaterial(ray,RAY_FLAG_NONE,k>0u,glossy && k == 0u,endpoint,transform,geometryMask);
#endif
        if (found && ((p.x+17u*p.y+frame)&31u)==0u && rasterCounts[GeometryHeader])
            ReportGeometry(instanceMeta.Load(endpoint.instanceId*MetaStride),glossy ? 1u : 2u);
        if (found) width += spread*endpoint.t;
        if ((giMode & RasterIndependent) && (parity == 21u || parity == 22u))
        {
            FrameEvent(1u);
            if (glossy) ProfileEvent(50u);
            else ProfileEvent(51u);
            if (!found)
            {
                if (water) ProfileEvent(52u);
                else ProfileEvent(53u);
            }
            if (found && !glossy && k+1u == steps)
            {
                FrameEvent(3u);
                if (giMode & RasterBounceCache) cached = CachedRasterEndpoint(ray,endpoint,h,light);
                if (cached) FrameEvent(2u);
            }
        }
        [branch] if (found && !cached)
        {
#if defined(DXR_SPLIT_SECOND) || defined(DXR_SPLIT_FIRST)
            transform = InstanceTransform(endpoint.instanceId);
#endif
            tailInstance = endpoint.instanceId;
            found = EvaluateSurface(ray,!glossy || k>0u,endpoint,transform,h,width);
        }
        if (found && (hybridInfo.x & HybridCensus))
        {
            if (h.dynamic) FrameEvent(54u);
            else FrameEvent(55u);
        }
    }
#ifdef DXR_FAST_DIFFUSE
    // Only the compact diffuse first segment is specialized. Later segments
    // can change lobes and always use the runtime material path.
    const bool fastDiffuse = true;
#else
    bool fastDiffuse = !glossy && ((giMode & RasterFastDiffuse) != 0u);
#endif
    bool terminated = false;
    float measuredLuma = -1.0;
    [branch] if (found && !cached)
        light = RasterEndpointLight(h,ray.Origin + h.paneOffset + h.t*ray.Direction,-ray.Direction,glossy,
            k+1u < steps,fastDiffuse,width,k,!reuse && parity == 22u,terminated,measuredLuma);
    if (!found)
    {
        light = 0.0;
        if (!water && ray.Direction.z > 0.0) light = SkyRadiance(ray.Direction);
    }
    reach = found ? h.t : ray.TMax;
    // Only one thread per 2x2 cell owns a reservoir. Reconnect static
    // diffuse paths before adding the current segment's glass and air.
    float4 connection = 0.0;
    if (reuse && !glossy && k == 0u && found && !h.ticker && !h.emissionChanged)
    {
        float fraction;
        light = ResampleGi(p>>1u,p,relative,ray.Origin,n,ray,h,light,seed,fraction,connection,measuredLuma);
        if (fraction > 0.0) RasterCount(12u);
    }
    [branch] if (tailReceiver && !glossy && found && !cached && k == 1u && steps == 2u)
        light = ReconnectTail(tailReceiver,tailInstance,p,n,ray,h,light,seed,connection);
    // Keep analytic fog on the fast path. Attenuate the endpoint and any
    // continuation by all intervening panes and emissive surface coverage.
    float4 air = SegmentAir(ray,reach,fastDiffuse);
    float distanceHit;
    uint animated;
    const uint glassMask = 8u | StorefrontMask;
    float3 cosineOnly;
    float4 emission = SurfaceEmission(ray,reach,distanceHit,animated,glossy ? EmitterCoverOwner(h) : 0u,
        glassMask,false,false,!glossy,cosineOnly);
    float3 sourceTint, surfaceLight;
    float3 through = PanePair(ray,reach,distanceHit,emission.a,glassMask,sourceTint,surfaceLight);
    float bsdfWeight = 1.0;
    // Pair one guided sample with this cosine sample, conditional on
    // choosing diffuse. Both share the lobe compensation in throughput.
    // The direct pass keeps the complementary analytic fraction.
    if (!glossy && (flags & FlagEmissive) && (flags & FlagHasEmissive))
    {
        bool overlap = EmitterOverlap(distanceHit,EmitterReach);
        uint guideSeed = Hash(seed ^ 0x681b443bu);
        float unused;
        float4 guide;
        // Match the cosine control even when a short camera range would
        // normally admit additional guide-only layers. Offline output only.
        float guideReach = !k && CameraOutput() == CameraEmitterMis ? min(EmitterReach,cosineReach) : EmitterReach;
        float3 guided = SampleEmitter(ray.Origin,n,ray.Direction,guideSeed,bsdfWeight,overlap,
            0.0,unused,guide,cosineReach,ray.TMin,guideReach);
        if (guide.w > 0.0)
        {
            RayDesc sourceRay = ray;
            sourceRay.Direction = guide.xyz;
            sourceRay.TMax = guide.w;
            sum += throughput*guided*SegmentAir(sourceRay,guide.w,fastDiffuse,true).a;
        }
    }
    float3 emitted = (emission.rgb*bsdfWeight + cosineOnly)*sourceTint;
    // Only the endpoint estimate was resampled. Emission, in-scattering
    // and later path vertices still belong to the original cosine ray.
    float3 attenuation = through*emission.a*air.a;
    [branch] if (connection.w > 0.0)
    {
        RayDesc link = ray;
        link.Direction = connection.xyz;
        link.TMax = connection.w;
        float source;
        float visibility = TraceLightingEmission(link,link.TMax,source,false).a;
        float waterT;
        if (IntersectWater(link,waterT) && waterT < link.TMax) visibility = 0.0;
        attenuation = PaneTransmission(link,link.TMax,glassMask)*visibility*SegmentAir(link,link.TMax,fastDiffuse,true).a;
    }
    float sourceAir = air.a;
    if (distanceHit > 0.0 && distanceHit < reach)
        sourceAir = SegmentAir(ray,distanceHit,fastDiffuse,true).a;
    // The independently drawn emitter has already contributed with its
    // original weight. Only the BSDF sample and its continuation change PDF.
    if (guideSample.key)
    {
        TrainGuide(guideSample,attenuation*light+emitted*sourceAir+surfaceLight*air.a+air.rgb);
        throughput /= guideSample.ratio;
    }
    // The mesh proposal is already in sum. Both diagnostics below use
    // the same corrected BSDF throughput as the final camera signal.
    [branch] if (!k && CameraOutput() >= CameraEmitterMis)
    {
        if (!glossy && CameraOutput() == CameraEmitterCosine)
            WriteCameraOutput(p,throughput*(emission.rgb+cosineOnly)*sourceTint*sourceAir);
        if ((!glossy && CameraOutput() == CameraEmitterMis) || (glossy && CameraOutput() == CameraEmitterGlossy))
            WriteCameraOutput(p,(sum-priorSum)+throughput*emitted*sourceAir);
    }
    sum += throughput*(attenuation*light+emitted*sourceAir+surfaceLight*air.a+air.rgb);
    // Limit only the new contribution. A rare later event must not
    // attenuate a valid mirror image or earlier direct illumination.
    float3 contribution = max(0.0,sum-priorSum);
    float limit = BounceLimit()*lerp(0.22,1.0,saturate(confidence));
    // Count actual traces after BSDF rejection and queue compaction. Mirror
    // the exit order below so an opaque emitter over water counts only once.
    [branch] if (parity == 22u && (hybridInfo.x & HybridCensus))
    {
        if (!k) SamplingEvent(PtTraceOne);
        else if (k == 1u) SamplingEvent(PtTraceTwo);
        else SamplingEvent(PtTraceThree);
        float weight = RadiancePeak(throughput);
        if (weight < 0.05) SamplingEvent(PtWeakWeight);
        else if (weight > 1.0) SamplingEvent(PtHighWeight);
        if (RadiancePeak(contribution) > limit) SamplingEvent(PtClipped);
        if (emission.a == 0.0) SamplingEvent(PtEndCover);
        else if (!found)
        {
            if (water) SamplingEvent(PtEndWater);
            else SamplingEvent(PtEndMiss);
        }
        else if (h.ticker) SamplingEvent(PtEndTicker);
        else if (terminated) SamplingEvent(PtEndCache);
        else if (k+1u == steps) SamplingEvent(PtEndDepth);
    }
    sum = priorSum + LimitRadiance(contribution,limit);
    if (CameraOutput() == CameraSegmentOne+k) WriteCameraOutput(p,sum-priorSum);
    throughput *= through*emission.a*air.a;
    if (emission.a == 0.0) return false;
    if (!found)
    {
        if (water) QueueWaterEndpoint(p,specular,ray,throughput,sum);
        return false;
    }
    // Non-terminal endpoints contain direct light only, even in the distance.
    if (h.ticker || terminated) return false;
    // Russian Roulette termination on 2+ bounce paths in multi-bounce PT (mode 22).
    if (!(hybridInfo.y & ReferenceFrame) && k >= 1u && k + 1u < steps)
    {
        SamplingEvent(PtThirdEligible);
        float survive = ThirdSurvival(RadiancePeak(throughput),hybridInfo.w);
        float draw = Random(seed);
        [branch] if (SequenceEnabled(DomainRoulette))
        {
            draw = CameraPair(p.y*renderSize.x+p.x,6u,DomainRoulette).y;
            SamplingEvent(SequenceLong);
        }
        if (draw >= survive)
        {
            SamplingEvent(PtThirdSkipped);
            return false;
        }
        throughput /= survive;
    }
    return k+1u < steps;
}

float3 RasterTransport(RayDesc camera, HitInfo firstHit, uint pixelIndex, uint2 p, bool reuse, uint steps, out float firstDistance, uint queuedJob)
{
    firstDistance = 0.0;
    float3 sum = 0.0, throughput = 1.0;
    HitInfo h = firstHit;
    RayDesc ray = camera;
    uint seed = Hash(pixelIndex ^ (frame*0x85ebca6bu));
    float width = PixelCone()*h.t;
    float incomingSpread = PixelCone();
    float confidence = 1.0;
    bool previousGlossy = false;
#ifdef DXR_SINGLE_BOUNCE
    [unroll] for (uint k=0; k<1u; ++k)
#else
    [loop] for (uint k=0; k<steps; ++k)
#endif
    {
        float3 n = h.worldNormal;
        bool glossy;
        float reach, spread;
        GuideDraw draw = (GuideDraw)0;
#ifdef DXR_SPLIT_FIRST
        if (splitHits[queuedJob].flags & PacketSkip) break;
#endif
#if defined(DXR_SPLIT_FIRST) && DXR_COMPACT_KIND == 0
        // The producer already evaluated the diffuse BSDF and rejected
        // invalid rays. Advance past SelectRasterLobe's one random draw.
        Random(seed);
        glossy = false;
        throughput = splitHits[queuedJob].shift;
        spread = PixelCone()+0.08;
        float2 diffuseUV = CameraPair(pixelIndex,0u,DomainDiffuse,false);
        draw = ChooseSector(h,camera.Origin+camera.Direction*h.t,pixelIndex,diffuseUV);
        ray.Direction = DiffuseDirection(n,diffuseUV);
        confidence = DiffuseConfidence(n,ray.Direction,1.0);
        SetBounceSegment(h,camera.Origin+camera.Direction*h.t,RayFace(h),false,0.0,ray);
#elif defined(DXR_SPLIT_FIRST)
        glossy = true;
        LoadGlossySample(pixelIndex,p,splitHits[queuedJob],ray,throughput,spread,confidence,seed);
        float range = (splitHits[queuedJob].flags & PacketLongRange) ? SharpReflectionRange : 64.0;
        SetBounceSegment(h,camera.Origin+camera.Direction*h.t,RayFace(h),true,range,ray);
#else
        if (!SampleRasterRay(h,n,pixelIndex,k,previousGlossy,seed,throughput,ray,glossy,spread,confidence,draw)) break;
#endif
        uint tailReceiver = TailReceiver(h,k,previousGlossy,pixelIndex);
        previousGlossy = glossy;
        // A polished next surface preserves the angular extent of the
        // incoming cone, including any earlier diffuse scatter.
        spread = max(incomingSpread,spread);
        incomingSpread = spread;
        bool more = TraceSegment(ray,k,steps,glossy,glossy && (giMode & RasterCompact),spread,width,confidence,reuse,p,camera.Direction*firstHit.t,n,
            seed,throughput,sum,h,reach,draw,tailReceiver,queuedJob);
        if (!k) firstDistance = reach;
#if defined(DXR_COMPACT_KIND) && DXR_COMPACT_KIND == 1
        // Mirror the moving endpoint across the receiver plane. The current
        // moment channels are scratch until AccumulateRaster replaces them.
        if (!k && h.motion.w > 0.0 && FilteredRoughness(firstHit) < 0.35 && !firstHit.dynamic)
        {
            float3 virtualPoint = camera.Direction*firstHit.t + reflect(ray.Direction*reach+h.paneOffset,n);
            float4 a = mul(relativeWorldToPreviousClip,float4(virtualPoint,1));
            float4 b = mul(relativeWorldToPreviousClip,float4(virtualPoint+reflect(h.motion.xyz,n),1));
            if (min(a.w,b.w) > nearClip)
            {
                float2 delta = (b.xy/b.w-a.xy/a.w)*float2(0.5,-0.5);
                if (all(isfinite(delta)) && all(abs(delta)<0.25))
                {
                    if (frame&1u) momentsB[p] = float4(delta,0,0);
                    else momentsA[p] = float4(delta,0,0);
                }
            }
        }
#endif
        if (!more) break;
        ray.Origin += h.paneOffset;
#if defined(DXR_WAVEFRONT) || defined(DXR_SPLIT_FIRST)
        if (giMode & RasterWavefront)
            QueueSegment(pixelIndex,1u,steps,glossy,glossy,h,ray,throughput,width,spread,seed,confidence);
#endif
    }
    return LimitRadiance(max(0.0,sum),BounceLimit());
}

// Reuse the two half-float moment channels left after luminance statistics
// (or actual RELAX ray lengths). Integers through 2047 are exact in FP16.
float2 HistorySurface(RasterSurface s, float historyLength)
{
    uint2 oct = uint2(round(float2(s.geometry.y & 65535u,s.geometry.y >> 16u) * (31.0 / 65535.0)));
    float2 rm = RasterRoughMetal(s);
    uint identity = s.material.y & 0x2fffff3fu;
    if (identity & (1u<<24u)) identity ^= Hash(s.material.z);
    if (s.material.y & 2048u) identity ^= Hash(s.geometry.w>>29u);
    // NRD stores path lengths in XY and does not use the five history
    // length bits in W. Keep the complete packed value exact in FP16.
    uint family = Hash(identity) & ((giMode & RasterNrd) ? 255u : 7u);
    if (giMode & RasterNrd) historyLength = 1.0;
    return float2(oct.x | (oct.y << 5u) | (uint(rm.y >= 0.5) << 10u),
        uint(round(saturate(rm.x)*7.0)) | (family << 3u) | (uint(clamp(historyLength,1.0,32.0)-1.0) << 6u));
}

float4 PreviousMoments(uint2 tap)
{
    return (frame & 1u) ? momentsA[tap] : momentsB[tap];
}

bool HistoryMatches(RasterSurface s, uint2 tap, out float4 m)
{
    m = PreviousMoments(tap);
    if (!all(isfinite(m))) return false;
    uint2 key = uint2(HistorySurface(s,1.0));
    uint2 old = uint2(m.zw);
    if (((old.x ^ key.x) & 1024u) || ((old.y ^ key.y) & ((giMode & RasterNrd) ? 2040u : 56u)) ||
        abs(int(old.y & 7u)-int(key.y & 7u)) > 1) return false;
    uint2 q = uint2(old.x & 31u,(old.x >> 5u) & 31u);
    uint2 oct = uint2(round(float2(q)*(65535.0/31.0)));
    return dot(UnpackOctUint(oct.x | (oct.y<<16u)),UnpackOctUint(s.geometry.y)) > 0.93;
}

bool HistoryMatches(RasterSurface s, uint2 tap)
{
    float4 unused;
    return HistoryMatches(s,tap,unused);
}

float4 ReadPreviousSignal(uint2 p, RasterSurface s, bool samePixel, out float4 moments)
{
    moments = 0.0;
    float2 prev = float2(p)+0.5-jitter+resolvedMotion[p]*float2(renderSize)+previousJitter;
    if (samePixel) prev = float2(p)+0.5;
    float expected = f16tof32(s.material.w & 65535u);
    if ((giMode & RasterHistoryValid) && expected > 0.0 && all(prev >= 0.0) && all(prev < float2(renderSize)))
    {
        uint2 tap = uint2(prev);
        float4 old = (frame & 1u) ? rasterHistoryA[tap] : rasterHistoryB[tap];
        [branch] if (!all(isfinite(old)) || old.w <= 0.0 || abs(old.w-expected) >= max(0.025,expected*0.003)) return 0.0;
        if (HistoryMatches(s,tap,moments))
        {
            return FreshSignal(old.rgb,(giMode & RasterNrd) ? moments.x : 1.0);
        }
    }
    return 0.0;
}

float4 PreviousSignal(uint2 p, RasterSurface s, bool samePixel = false)
{
    float4 unused;
    return ReadPreviousSignal(p,s,samePixel,unused);
}

float4 CurrentMoments(uint2 p)
{
    return (frame & 1u) ? momentsB[p] : momentsA[p];
}

float3 RasterHistory(uint2 p, RasterSurface s, float3 light, float z, bool stable, float4 signal, bool refresh)
{
    float luma = dot(light, float3(0.2126, 0.7152, 0.0722));
    float m1 = luma, m2 = luma * luma, histLen = 1.0;
    if (stable && !refresh)
    {
        if (signal.w < 0.0)
        {
            light = signal.rgb;
            luma = dot(light, float3(0.2126, 0.7152, 0.0722));
            m1 = luma; m2 = luma * luma; histLen = 8.0;
        }
        else
        {
            float4 oldM;
            float4 old = ReadPreviousSignal(p,s,false,oldM);
            if (old.w > 0.0)
            {
                float2 delta = resolvedMotion[p]*float2(renderSize)+previousJitter-jitter;
                float confidence = 1.0-smoothstep(0.5,10.0,length(delta));
                float lNew = RadiancePeak(light);
                float lOld = RadiancePeak(old.rgb);
                float keep = min(1.0,(0.15+min(lNew,lOld)*2.5)/max(max(lNew,lOld),1e-4));
                if (lNew < lOld && confidence > 0.5)
                    keep = max(keep, lerp(0.55, 0.85, confidence));
                float maxWeight = (s.material.y & (1u<<24u)) ? 0.45 : (parity == 22u ? 0.90 : 0.84);
                if (CameraStudyEnabled(StudyResponsive)) maxWeight = min(maxWeight,lerp(0.35,0.78,confidence));
                float w = keep*lerp(0.25,maxWeight,confidence);
                light = lerp(light,old.rgb,w);
                if (giMode & RasterFinalFilter)
                {
                    float mw = min(w, 0.85);
                    m1 = lerp(luma, oldM.x, mw);
                    m2 = lerp(luma * luma, oldM.y, mw);
                    histLen = min(float(uint(oldM.w) >> 6u) + 2.0, 32.0);
                }
            }
        }
    }
    float4 value = float4(light,stable ? z : 0.0);
    if (frame & 1u) rasterHistoryB[p] = value;
    else rasterHistoryA[p] = value;
    if (stable)
    {
        float4 mVal = float4(clamp(m1, 0.0, 65504.0), clamp(m2, 0.0, 65504.0), HistorySurface(s,histLen));
        if (frame & 1u) momentsB[p] = mVal;
        else momentsA[p] = mVal;
    }
    return light;
}

RWStructuredBuffer<uint2> directA : register(u66);
RWStructuredBuffer<uint2> directB : register(u67);

// M is at most 1 + 6 + 3*2. Use two spare bits above M to invalidate
// the newly lit side of a moving shadow as well as the current blocker.
bool RefreshShadow(uint index)
{
    if (!(giMode & RasterDirectHistory) || !(hybridInfo.y & MovingShadows)) return false;
    uint packed = (frame & 1u) ? directB[index].x : directA[index].x;
    return (packed & 0x3000u) != 0u;
}

uint2 PreviousLamp(RasterSurface s, int2 tap)
{
    if (any(tap<0) || any(tap>=int2(renderSize))) return 0u;
    float expected = f16tof32(s.material.w & 65535u);
    float depth = (frame & 1u) ? rasterHistoryA[tap].w : rasterHistoryB[tap].w;
    if (!(expected>0.0 && abs(abs(depth)-expected)<max(0.025,expected*0.003) && depth!=0.0) ||
        !HistoryMatches(s,uint2(tap))) return 0u;
    uint index = tap.y*renderSize.x+tap.x;
    return (frame & 1u) ? directA[index] : directB[index];
}

uint3 SpatialLamps()
{
    if (!gLampHistory.w) return 0u;
    RasterSurface s = rasterSurfaces[gLampHistory.w-1u];
    int2 prev = int2(gLampHistory.yz);
    uint quadrant = frame;
    [branch] if (SequenceEnabled(DomainDi))
    {
        quadrant = uint(4.0*CameraPair(gLampHistory.w-1u,5u,DomainDi).x);
        SamplingEvent(SequenceDi);
    }
    int d = (quadrant & 2u) ? -1 : 1;
    int2 axis = (quadrant & 1u) ? int2(d,0) : int2(0,d);
    int2 side = int2(-axis.y,axis.x);
    return uint3(PreviousLamp(s,prev+axis).x,PreviousLamp(s,prev+side).x,
        PreviousLamp(s,prev-axis-side).x);
}

void StoreLamp(uint index, uint2 value)
{
    if (frame & 1u) directB[index] = value;
    else directA[index] = value;
}

// The solar queue runs before any secondary lighting reads filterScratch.
// Preserve the skin diffusion auxiliary channel and the current lamp hint.
[numthreads(64,1,1)]
void TraceSolarQueue(uint3 tid : SV_DispatchThreadID)
{
    uint job = tid.x + tid.y*DispatchRow*64u;
    if (job >= rasterCounts[SolarJobs+dispatchIndex*HitCounters]) return;
    HitPacket packet = splitHits[job];
    uint index = packet.record;
    uint2 p = uint2(index%renderSize.x,index/renderSize.x);
    gSunBlocker = packet.primitiveId;
    gTrackBlockers = (packet.flags & 1u)!=0u;
    float d = TraceSunOccluderDist(packet.local,packet.shift,min(maxRayDistance,120.0),packet.distanceHit);
    nrdInPenumbra[p] = d>=65504.0 ? 65504.0 : min(d*SunTangent()*0.5,32768.0);
    if (!(packet.flags & 2u))
    {
        float4 v = filterScratch[p];
        v.a = d>=65504.0 ? 1.0 : 0.0;
        filterScratch[p] = v;
    }
    if ((giMode & RasterDirectHistory) && !(packet.flags & 4u))
    {
        uint2 value = (frame & 1u) ? directB[index] : directA[index];
        if (gMovingBlocker)
        {
            if (!(packet.flags & 8u)) SamplingEvent(4u);
            value.x = 3u<<12u;
        }
        value.y = (value.y & 65535u) | (gSunBlocker<=65535u ? gSunBlocker<<16u : 0u);
        StoreLamp(index,value);
    }
}

[numthreads(8,8,1)]
void ShadeRaster(uint3 tid : SV_DispatchThreadID)
{
    uint2 p = tid.xy;
#ifdef DXR_QUEUE_SUN
    p.y += dispatchIndex*splitOptions.w/renderSize.x;
#endif
    if (any(p >= renderSize)) return;
    uint index = p.y*renderSize.x+p.x;
    if (giMode & RasterDirectHistory) StoreLamp(index,0u);
    RasterSurface s = rasterSurfaces[index];
    if (s.material.y & (1u<<31))
    {
        if (giMode & RasterNrd) nrdInPenumbra[p] = 65504.0;
        // TraceRasterBounce clears this pixel in the current history.
        litComposite[p] = sceneColor[p];
        return;
    }
    HitInfo hit = RasterMaterial(s);
    bool solid = hit.t > 0.0;
    bool water = (s.material.y & (1u<<28)) != 0u;
    RayDesc ray = CameraSegment(p);
    if (parity >= 16u && parity <= 20u)
    {
        float3 value = 0.0;
        if (parity == 16u)
        {
            uint state = s.panes.x;
            value = state == 1u ? float3(0.16,0.16,0.16) : state == 2u ? float3(1,0,0) :
                state == 3u ? float3(1,0.32,0) : state == 4u ? float3(0,0.9,0.65) :
                state == 5u ? float3(0.9,0,1) : state == 6u ? float3(0,0.35,0.8) : 0.0;
        }
        else if (solid)
        {
            float2 motion = resolvedMotion[p];
            value = parity == 17u ? hit.albedo : parity == 18u ? hit.worldNormal*0.5+0.5 :
                parity == 19u ? float3(hit.roughness,hit.metallic,hit.specular*4.0) :
                float3(saturate(0.5+motion*16.0),hit.dynamic ? 1.0 : 0.0);
        }
        litComposite[p] = float4(value,1);
        return;
    }

    float3 colour = 0.0;
    bool traceBounce = false;
    if (solid && !water)
    {
        // Independent cameras classify the same surface used for transport.
        bool matte = HybridMatte(hit);
        if (hybridInfo.x & HybridCensus)
        {
            if (hit.vehicleOwner) FrameEvent(4u);
            else if (hit.family & 1u) FrameEvent(5u);
            else if (hit.foliage) FrameEvent(6u);
            else if (hit.dynamic) FrameEvent(7u);
            else if (hit.metallic > 0.1 || hit.coatCode || hit.flakes) FrameEvent(8u);
            else if (matte) FrameEvent(9u);
            else if (OrdinaryDiffuseReceiver(hit)) FrameEvent(10u);
            else FrameEvent(11u);
        }
        float3 pos = ray.Origin+ray.Direction*hit.t;
        float3 interiorBoost = 0.0;
        if (parity >= 21u)
        {
            if (!(giMode & RasterIndependent))
            {
                float puddleMask = ApplyPuddle(hit,pos);
                ApplyMicroDetail(hit,pos,puddleMask);
            }
            interiorBoost = WindowInterior(hit,pos,ray.Direction);
        }
        if (!ShadeTicker(hit,pos,-ray.Direction,colour))
        {
            traceBounce = parity >= 21u;
            // Keep the game's ambient hemisphere in hybrid mode. The sampled
            // continuation replaces a fraction of that estimate, not the sun.
            uint shadowAge = 0u;
            gTrackBlockers = (giMode & RasterDirectHistory) && (hybridInfo.y & MovingShadows) && !hit.dynamic;
            if ((giMode & RasterDirectHistory) && (giMode & RasterHistoryValid) && (lightCount || sunIntensity > 0.0) && !hit.dynamic)
            {
                float2 travel = resolvedMotion[p]*float2(renderSize);
                float2 prev = float2(p)+0.5-jitter+travel+previousJitter;
                if (all(prev >= 0.0) && all(prev < float2(renderSize)))
                {
                    uint2 old = PreviousLamp(s,int2(prev));
                    gLampBlocker = old.y&65535u;
                    gSunBlocker = old.y>>16u;
                    if (gTrackBlockers) shadowAge = (old.x>>12u)&3u;
                    if (!shadowAge)
                    {
                        gLampHistory = uint4(old.x,uint2(prev),index+1u);
                        gStableLampReceiver = gTrackBlockers && dot(travel,travel) < 0.0625 &&
                            !hit.foliage && !hit.vehicleOwner && !hit.coatCode && hit.roughness >= 0.35 &&
                            s.panes.x == 0x3fffffffu && RasterPaneDistance(s) == 0.0;
                    }
                }
            }
            float ambient = traceBounce ? CameraAmbientWeight(hit) : 1.0;
            colour = RebuiltLight(hit,pos,-ray.Direction,PrimaryLightOptions(index,parity == 22u,ambient)) + interiorBoost;
            if (CameraOutput() >= CameraSunDiffuse && CameraOutput() <= CameraLocal)
                WriteCameraOutput(p,gCameraDirect);
            if (matte)
            {
                float3 f0 = lerp(hit.specular.xxx,saturate(hit.albedo),hit.metallic);
                colour += SurfaceSkySpecular(hit.worldNormal,-ray.Direction,hit.roughness,f0);
            }
#ifdef DXR_QUEUE_SUN
            if (gQueueSun)
            {
                SamplingEvent(21u);
                uint lanes = WaveActiveCountBits(true);
                uint offset = 0u;
                if (WaveIsFirstLane())
                {
                    InterlockedAdd(rasterCounts[SolarJobs+dispatchIndex*HitCounters],lanes,offset);
                    GrowDispatch(solarArgs,dispatchIndex*3u,3u,offset,offset+lanes,false);
                }
                uint jobFlags = (gTrackBlockers ? 1u : 0u) |
                    (hit.dynamic && (hit.family & 1u) ? 2u : 0u) |
                    (hit.dynamic ? 4u : 0u) | (gMovingBlocker ? 8u : 0u);
                HitPacket packet = PackSolar(index,jobFlags,gSunBlocker,gSunOrigin,gSunDirection,gSunMinT);
                splitHits[WaveReadLaneFirst(offset)+WavePrefixCountBits(true)] = packet;
            }
#endif
            gTrackBlockers = false;
            if ((giMode & RasterDirectHistory) && !hit.dynamic)
            {
                if (gMovingBlocker) { shadowAge = 3u; SamplingEvent(4u); }
                else if (shadowAge) --shadowAge;
                StoreLamp(index,uint2(shadowAge ? shadowAge<<12u : gSelectedLamp,
                    (gLampBlocker <= 65535u ? gLampBlocker : 0u) | (gSunBlocker <= 65535u ? gSunBlocker<<16u : 0u)));
            }
            if (giMode & RasterNrd)
            {
                // Static bounce reuse reads raw sun visibility from alpha.
                // Moving skin cannot enter that cache, so retain its local
                // irradiance here for the post-SIGMA diffusion step instead.
                float aux = gDeferredSunHitDist >= 65504.0 ? 1.0 : 0.0;
                if ((giMode & RasterIndependent) && hit.dynamic && (hit.family & 1u))
                {
                    float3 weights = float3(0.2126,0.7152,0.0722);
                    aux = dot(colour,weights)/max(0.06,dot(hit.albedo,weights));
                    aux = isfinite(aux) ? clamp(aux,0.0,65504.0) : 0.0;
                }
                filterScratch[p] = float4(all(isfinite(gDeferredSunLight)) ? clamp(gDeferredSunLight,0.0,65504.0) : 0.0,aux);
                float tanSun = SunTangent();
                float pen = gDeferredSunHitDist >= 65504.0 ? 65504.0 : min(gDeferredSunHitDist * tanSun * 0.5, 32768.0);
                nrdInPenumbra[p] = pen;
                // Keep the full direct result available to secondary rays
                // until PrepareNrd has finished reading the bounce histories.
                float3 local = all(isfinite(gSampledLocal)) ? min(gSampledLocal,65504.0) : 0.0;
                nrdInDiff[p] = float4(local,0.0);
            }
        }
    }
    else if (!water)
    {
        float4 farH = farHorizonTex[p];
        colour = (farH.a > 0.5 && all(isfinite(farH.rgb))) ? farH.rgb : PrimarySkyRadiance(ray.Direction, p);
        if (farH.a > 0.5 && heightFog.x <= 0.0)
        {
            // Preserve the procedural horizon for producers without a profile.
            float haze = 1.0-exp(-max(0.0,farH.a-220.0)*lerp(0.00048,0.0012,saturate(wetness)));
            colour = lerp(colour,max(skyHorizonColor,float3(0.08,0.11,0.16)),haze*0.88);
        }
    }
    else if (parity >= 21u) QueueWater(index | PrimaryWaterJob);
    // Alpha is private to the lighting passes until the final composite.
    if ((giMode & RasterNrd) && !traceBounce) nrdInPenumbra[p] = 65504.0;
    litComposite[p] = float4(all(isfinite(colour)) ? clamp(colour,0.0,65504.0) : 0.0,(traceBounce || parity == 15u) ? 1.0 : 0.0);
}

float4 CurrentSignal(uint2 p)
{
    return (frame & 1u) ? rasterHistoryB[p] : rasterHistoryA[p];
}

float4 ScratchSignal(uint2 p)
{
    return (frame & 1u) ? rasterHistoryA[p] : rasterHistoryB[p];
}

void StoreSignal(uint2 p, float4 value)
{
    if (frame & 1u) rasterHistoryB[p] = value;
    else rasterHistoryA[p] = value;
}

void StoreScratchSignal(uint2 p, float4 value)
{
    if (frame & 1u) rasterHistoryA[p] = value;
    else rasterHistoryB[p] = value;
}

float4 CurrentSpecSignal(uint2 p)
{
    return (frame & 1u) ? rasterSpecHistoryB[p] : rasterSpecHistoryA[p];
}

void StoreSpecSignal(uint2 p, float4 value)
{
    if (frame & 1u) rasterSpecHistoryB[p] = value;
    else rasterSpecHistoryA[p] = value;
}

float3 SecondaryWaterNormal(float3 pos, float3 incoming)
{
    float2 wake, ripple;
    float side = incoming.z > 0.0 ? -1.0 : 1.0;
    float3 normal = SurfaceWaveNormal(0.0,pos,wake,ripple)*side;
    if (dot(normal,incoming) >= 0.0 || reflect(incoming,normal).z*side <= 0.0)
        normal = float3(0,0,side);
    return normal;
}

// Resolve after all continuations and before temporal accumulation. Primary
// water already has alpha zero, excluding it from bounce classification.
[numthreads(64,1,1)]
void ShadeRasterWater(uint3 tid : SV_DispatchThreadID)
{
    uint job = tid.x + tid.y*DispatchRow*64u;
    if (job >= rasterCounts[WaterJobCount]) return;
    uint record = waterJobs[job];
    uint index = record & 0x3fffffffu;
    uint2 p = uint2(index%renderSize.x,index/renderSize.x);
    bool primary = (record & PrimaryWaterJob) != 0u;
    bool specular = (record & SpecularWaterJob) != 0u;
    float3 pos, incoming, normal, weight, base;
    float distanceHit = 0.0;
    if (primary)
    {
        HitInfo hit = RasterMaterial(rasterSurfaces[index]);
        RayDesc camera = CameraSegment(p);
        incoming = camera.Direction;
        pos = camera.Origin+incoming*hit.t;
        normal = hit.worldNormal;
        weight = 1.0-saturate((hit.roughness-0.045)/0.335);
        base = hit.albedo*(ambientColor*ambientScale+sunColor*sunIntensity*saturate(sunDirection.z));
    }
    else
    {
        PathState state = pathStates[index];
        pos = state.origin;
        incoming = UnpackOctUint(state.direction);
        normal = SecondaryWaterNormal(pos,incoming);
        float4 factors = float4(UnpackHalf2(state.weightCone.x),UnpackHalf2(state.weightCone.y));
        float4 signal = specular ? CurrentSpecSignal(p) : CurrentSignal(p);
        weight = factors.xyz;
        base = signal.rgb*factors.w;
        distanceHit = signal.w;
    }
    float3 colour = base+weight*WaterInterface(pos,incoming,normal);
    if (!all(isfinite(colour))) colour = 0.0;
    if (primary)
        litComposite[p] = float4(clamp(colour,0.0,65504.0),0.0);
    else
    {
        float4 result = float4(LimitRadiance(max(0.0,colour),BounceLimit()),distanceHit);
        if (specular) StoreSpecSignal(p,result);
        else StoreSignal(p,result);
    }
}

float4 PreviousSpecSignal(uint2 p, RasterSurface s, bool samePixel = false, float2 endpointMotion = 0.0)
{
    float2 prev = float2(p)+0.5-jitter+(resolvedMotion[p]+endpointMotion)*float2(renderSize)+previousJitter;
    if (samePixel) prev = float2(p)+0.5;
    float expected = f16tof32(s.material.w & 65535u);
    if ((giMode & RasterHistoryValid) && expected > 0.0 && all(prev >= 0.0) && all(prev < float2(renderSize)))
    {
        uint2 tap = uint2(prev);
        float4 moments;
        float4 old = (frame & 1u) ? rasterSpecHistoryA[tap] : rasterSpecHistoryB[tap];
        [branch] if (!all(isfinite(old)) || old.w <= 0.0 || abs(old.w-expected) >= max(0.025,expected*0.003)) return 0.0;
        if (HistoryMatches(s,tap,moments))
            return FreshSignal(old.rgb,(giMode & RasterNrd) ? moments.y : 1.0);
    }
    return 0.0;
}

float3 RasterSpecHistory(uint2 p, RasterSurface s, float3 light, float z, bool stable, float4 signal, float2 endpointMotion, bool refresh)
{
    if (stable && !refresh)
    {
        if (signal.w < 0.0) light = signal.rgb;
        else
        {
            float4 old = PreviousSpecSignal(p,s,false,endpointMotion);
            if (old.w > 0.0)
            {
                float2 delta = (resolvedMotion[p]+endpointMotion)*float2(renderSize)+previousJitter-jitter;
                float confidence = 1.0-smoothstep(0.5,8.0,length(delta));
                float lNew = RadiancePeak(light);
                float lOld = RadiancePeak(old.rgb);
                float keep = min(1.0,(0.15+min(lNew,lOld)*2.5)/max(max(lNew,lOld),1e-4));
                float maxWeight = (s.material.y & (1u<<24u)) ? 0.40 : 0.78;
                if (CameraStudyEnabled(StudyResponsive)) maxWeight = min(maxWeight,lerp(0.25,0.62,confidence));
                light = lerp(light,old.rgb,keep*lerp(0.20,maxWeight,confidence));
            }
        }
    }
    float4 value = float4(light,stable ? z : 0.0);
    StoreSpecSignal(p,value);
    return light;
}

#ifndef DXR_SINGLE_BOUNCE
// Each tile owns its queues. No global append buffer or CPU readback.
groupshared uint bounceCounts;
groupshared uint bouncePixels[128];
#endif

bool QuarterReceiver(HitInfo h);

// Limit the experiment to receivers already eligible for compact quarter
// sampling. A stationary camera still rotates and jitters the guide pixel.
uint DiffusePeriod(uint2 p, RasterSurface s, HitInfo h, bool samePixel)
{
    if (!CameraExperiment(VariableGiRate) || CameraLoad()<4u ||
        !(giMode & RasterNrd) || !(giMode & RasterAdaptive) ||
        !(giMode & RasterDirectHistory) || !(hybridInfo.y & MovingShadows) ||
        (giMode & RasterGiMask) != RasterGiReuse || !QuarterReceiver(h) ||
        !h.staticBuilding || !BroadDielectric(h)) return 0u;
    if (s.panes.x != 0x3fffffffu || RasterPaneDistance(s)>0.0) return 1u;
    float expected = f16tof32(s.material.w & 65535u);
    if (!(expected>0.0)) return 1u;
    // Without a stationary, measured guide retain the normal compact
    // schedule. A missing endpoint is common for sky and cache hits.
    // Keep its owner due even after a deferred Hybrid observation.
    if (!samePixel) return 4u;
    float4 guide = previousSurface[p>>1u];
    if (!(guide.z>0.0)) return 4u;
    if (!(abs(guide.z-expected)<max(0.025,expected*0.003) &&
        dot(h.worldNormal,UnpackOctNormal(guide.xy))>0.985))
    {
        SamplingEvent(RateEdge);
        return 1u;
    }
    if (!(guide.w>0.0)) return 4u;
    uint packed = uint(guide.w);
    if (hybridInfo.x & HybridCensus)
    {
        // The only zero-transition states are a first sample and a jump.
        if (packed <= 64u) SamplingEvent(RateFirst);
        else if (packed <= 512u) SamplingEvent(RateJump);
    }
    // Keep PT's rotating owner fresh. A Hybrid matte receiver has no
    // glossy job and can defer one update with valid same-pixel history.
    bool distant = parity == 21u && h.t>20.0 && h.roughness>=0.8;
    return GiUpdatePeriod(packed,CameraLoad(),distant);
}

uint PlanBounce(uint2 p, out HitInfo hit, out uint period)
{
    period = 0u;
    hit = (HitInfo)0;
    if (any(p >= renderSize)) return 0u;
    uint index = p.y*renderSize.x+p.x;
    RasterSurface s = rasterSurfaces[index];
    if ((s.material.y & (1u<<31)) || litComposite[p].a == 0.0)
    {
        StoreSignal(p,0.0);
        if (giMode & RasterCompact) StoreSpecSignal(p,0.0);
        return 0u;
    }
    hit = RasterMaterial(s);
    if (parity == 21u && CameraLoad() >= 5u && CameraAmbientWeight(hit) >= 1.0)
    {
        // Keep the receiver valid for direct lighting, SIGMA and the
        // motion guides. Zero indirect energy is a measured value here.
        StoreSignal(p,FreshSignal(0.0,0.0));
        if (giMode & RasterCompact) StoreSpecSignal(p,FreshSignal(0.0,0.0));
        SamplingEvent(FarHemisphere);
        return 0u;
    }
    bool roughStatic = SurfaceSupportsHistoryReuse(hit);

    // Rotate the expensive sample over a static 2x2 cell. Reproject only
    // opaque rough surfaces. Disocclusions and moving edges trace immediately.
    float2 motion = resolvedMotion[p]*float2(renderSize);
    // Motion already excludes projection jitter. A stationary surface can
    // retain its own previous subpixel sample if depth still agrees. Never
    // chain held samples across pixels as the 2x2 update phase rotates.
    float2 reprojection = motion+previousJitter-jitter;
    bool samePixel = (giMode & RasterStaticHistory) && dot(motion,motion) < 0.01;
    bool allowMotionReuse = (giMode & RasterFinalFilter) != 0u && hit.roughness >= 0.45 && dot(motion, motion) < 25.0;
    bool scheduled = RasterRepresentative(p);
    bool rateLimited = false;
    // Let a distant dry receiver defer at most one scheduled update.
    // Alternate whole four-frame cycles so no pixel can starve. Hold only
    // validated, same-pixel history. Skip neither motion nor disocclusions.
    bool scalable = (hybridInfo.x & HybridDiffuseRate) && OrdinaryDiffuseReceiver(hit) && hit.roughness >= 0.72;
    period = DiffusePeriod(p,s,hit,samePixel);
    if (period)
    {
        if (period == 1u) { scheduled = true; SamplingEvent(RateFull); }
        else if (period == 2u)
        {
            scheduled = ((p.x^p.y^frame)&1u)==0u || scheduled;
            SamplingEvent(RateHalf);
        }
        else
        {
            SamplingEvent(RateQuarter);
            if (period == 8u && scheduled && DeferGiOwner(frame,Hash((p.x>>1u)^Hash(p.y>>1u))))
            {
                scheduled = false;
                rateLimited = true;
            }
        }
    }
    else if (scheduled && samePixel && hit.staticBuilding && hit.t > (scalable ? 6.0 : 12.0) &&
        DiffusePressure() > 0.0 && HybridMatte(hit))
    {
        uint phase = Hash(index);
        float rate = DiffusePressure()*(scalable ? smoothstep(6.0,22.0,hit.t) : smoothstep(12.0,40.0,hit.t));
        if ((((frame>>2u)^phase)&1u) && float((phase>>8u)&65535u) < rate*65536.0)
        {
            scheduled = false;
            rateLimited = scalable;
        }
    }
    if (RefreshShadow(index)) { scheduled = true; SamplingEvent(5u); }
    if ((giMode & RasterAdaptive) && (giMode & RasterHistoryValid) && roughStatic && !scheduled &&
        s.panes.x == 0x3fffffffu && RasterPaneDistance(s) == 0.0 &&
        (allowMotionReuse || (dot(motion,motion) < 0.25 && (samePixel || all(abs(reprojection) < 0.5)))))
    {
        float4 old = PreviousSignal(p,s,samePixel);
        if (old.w > 0.0)
        {
            if (rateLimited)
            {
                ProfileEvent(104u);
                if (period == 8u) SamplingEvent(RateDeferred);
            }
            if (!period) RasterCount(14u);
            StoreSignal(p,HeldSignal(old));
            if (giMode & RasterCompact)
            {
                float4 oldSpec = PreviousSpecSignal(p,s,samePixel);
                StoreSpecSignal(p,HeldSignal(oldSpec));
            }
            return 0u;
        }
    }
#ifdef DXR_SINGLE_BOUNCE
    // The compact one-segment variant is never selected for independent PT.
    if (parity == 22u) RasterCount(13u);
    return 1u;
#else
    uint steps = parity == 22u ? 3u : 1u;
    // Choose the terminal lighting model before tracing or queueing any work.
    uint fixedDepth = hybridInfo.w & 255u;
    if (steps > 1u && fixedDepth)
    {
        if (fixedDepth < 3u) RasterCount(13u);
        return fixedDepth;
    }
    if (steps > 1u && (giMode & RasterIndependent) && CameraLoad() > 0u &&
        (giMode & RasterHistoryValid) && !(hybridInfo.y & ReferenceFrame))
    {
        // Select the terminal vertex before shading so it receives full
        // lighting. Never drop already weighted continuation jobs.
        float demand = DiffusePressure();
        bool broad = BroadDielectric(hit) && hit.t > 4.0 && !RefreshShadow(index);
        float reduction = broad ? demand * lerp(1.0,1.9,smoothstep(4.0,24.0,hit.t)) :
            demand * smoothstep(0.25,0.65,hit.roughness);
        if (hit.coatCode || hit.flakes || hit.vehicleOwner || hit.metallic >= 0.5 || hit.customPbr)
            reduction = 0.0;
        float phase = float(Hash(index ^ (frame*0x3c6ef35fu)) & 65535u)/65536.0;
        steps -= uint(floor(reduction+phase));
        if (steps < 3u) RasterCount(13u);
    }
    else if (steps > 1u && (giMode & RasterAdaptive) && !(giMode & RasterIndependent))
    {
        RayDesc ray = CameraSegment(p);
        float z = hit.t*dot(worldToClip[3].xyz,ray.Direction);
        float speed = length(motion);
        // Stagger the transition instead of changing every path at once.
        float demand = max(smoothstep(1.0,13.0,speed),smoothstep(20.0,90.0,z));
        demand = max(demand,smoothstep(0.12,0.95,budgetPressure));
        float threshold = float(Hash(index ^ (frame*0x27d4eb2du)) & 65535u)/65536.0;
        steps = 3u-uint(floor(2.0*demand+threshold));
        if (steps < 3u) RasterCount(13u);
    }
    return steps;
#endif
}

uint PrepareBounce(uint2 p, out HitInfo hit, out uint period)
{
    uint steps = PlanBounce(p,hit,period);
    // A nonzero period with zero steps means a validated hold. Only an
    // eighth-rate owner saved a job relative to the quarter-rate schedule.
    // Spend at most one such job per skipped owner in this wave.
    [branch] if (parity == 21u && CameraStudyEnabled(StudyRedistribute))
    {
        bool saved = !steps && period == 8u && RasterRepresentative(p);
        bool candidate = !steps && period == 2u;
        uint spare = WaveActiveCountBits(saved);
        uint rank = WavePrefixCountBits(candidate);
        uint requests = WaveActiveCountBits(candidate);
        uint start = Hash(frame ^ WaveReadLaneFirst(p.y*renderSize.x+p.x)) % max(requests,1u);
        if (candidate && (rank+requests-start)%max(requests,1u) < spare)
        {
            steps = 1u;
            period = 1u;
            SamplingEvent(RateReassigned);
        }
    }
    if (!steps && period) RasterCount(14u);
    return steps;
}

// Only the final owner writes a reservoir. A lane can hand its work to
// another wave, so clearing live tags before the handoff would race.
void ClearBounceCell(uint2 p)
{
    uint2 cell = p>>1u;
    giReservoirs[cell*uint2(4,2)+uint2(3,0)] = 0u;
    lightingSurface[cell] = 0.0;
}

void FinishRasterBounce(uint2 p, uint steps, uint queuedJob = 0u)
{
    RasterCount(15u);
    uint index = p.y*renderSize.x+p.x;
    RasterSurface s = rasterSurfaces[index];
    HitInfo hit = RasterMaterial(s);
    RayDesc ray = CameraSegment(p);
    bool reuse = (giMode & RasterGiMask) && RasterRepresentative(p);
    if (reuse)
    {
        ClearBounceCell(p);
        // A terminal estimate includes ambient and guided emission. Never
        // mix it into a reservoir containing direct-only first vertices.
        reuse = SurfaceSupportsHistoryReuse(hit) && !RefreshShadow(index) &&
            !(parity == 22u && steps == 1u && CameraLoad() > 0u);
        // Adaptive GI publishes the complete guide with its reservoir.
        if (reuse && !TrackGiVariation())
        {
            float z = hit.t*dot(worldToClip[3].xyz,ray.Direction);
            lightingSurface[p>>1u] = float4(PackOctNormal(hit.worldNormal),z,0.0);
        }
    }
    if (parity == 22u && (CameraLoad() > 0u || (hybridInfo.w & 255u)))
    {
        if (steps == 1u) SamplingEvent(ShortPathOne);
        else if (steps == 2u) SamplingEvent(ShortPathTwo);
    }
    float firstDistance;
    float3 bounce = RasterTransport(ray,hit,index,p,reuse,steps,firstDistance,queuedJob);
    float3 clean = all(isfinite(bounce)) ? bounce : 0.0;
#if defined(DXR_COMPACT_KIND)
    float2 motion = resolvedMotion[p]*float2(renderSize);
    bool samePixel = (giMode & RasterStaticHistory) && dot(motion,motion) < 0.01;
#if DXR_COMPACT_KIND == 0
    StoreSignal(p,FreshSignal(clean,firstDistance));
    bool refresh = RefreshShadow(index);
    if (refresh) SamplingEvent(RefreshDiffuse);
    float4 oldSpec = (refresh || HybridMatte(hit)) ? 0.0 : PreviousSpecSignal(p,s,samePixel);
    StoreSpecSignal(p,HeldSignal(oldSpec));
#else
    StoreSpecSignal(p,FreshSignal(clean,firstDistance));
    bool refresh = RefreshShadow(index);
    if (refresh) SamplingEvent(RefreshGlossy);
    float4 oldDiff = refresh ? 0.0 : PreviousSignal(p,s,samePixel);
    StoreSignal(p,HeldSignal(oldDiff));
#endif
#else
    StoreSignal(p,FreshSignal(clean,firstDistance));
#endif
}

[numthreads(16,8,1)]
void TraceRasterBounce(uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    uint2 base = group.xy*uint2(16,8);
    uint2 p = base+uint2(lane&15u,lane>>4u);
    HitInfo hit;
    uint unusedPeriod;
    uint steps = PrepareBounce(p,hit,unusedPeriod);
    if (!steps && all(p < renderSize) && (giMode & RasterGiMask) && RasterRepresentative(p))
        ClearBounceCell(p);

#ifdef DXR_SINGLE_BOUNCE
    // The host selects this variant only for uniform one-segment paths.
    if (steps) FinishRasterBounce(p,1u);
#else
    [branch] if (giMode & RasterTileQueue)
    {
        if (!lane) bounceCounts = 0u;
        GroupMemoryBarrierWithGroupSync();
        // One byte per path length. At most 128 votes per tile means
        // packed wave sums cannot carry into the adjacent counter.
        uint shift = steps*8u;
        uint vote = steps ? (1u<<shift) : 0u;
        uint votes = WaveActiveSum(vote);
        uint offset = 0u;
        if (WaveIsFirstLane()) InterlockedAdd(bounceCounts,votes,offset);
        uint rank = ((WaveReadLaneFirst(offset)+WavePrefixSum(vote))>>shift)&255u;
        GroupMemoryBarrierWithGroupSync();
        uint shortCount = (bounceCounts>>8u)&255u;
        uint mediumCount = (bounceCounts>>16u)&255u;
        uint longCount = bounceCounts>>24u;
        if (steps)
        {
            if (steps >= 2u) rank += shortCount;
            if (steps == 3u) rank += mediumCount;
            bouncePixels[rank] = lane | (steps<<8u);
        }
        GroupMemoryBarrierWithGroupSync();
        if (lane >= shortCount+mediumCount+longCount) return;
        uint job = bouncePixels[lane];
        p = base+uint2(job&15u,(job>>4u)&7u);
        steps = job>>8u;
    }
    else if (!steps) return;

    FinishRasterBounce(p,steps);
#endif
}

// Shade a rotating quarter of smooth diffuse regions. The compact queues
// still carry full-resolution pixel indices, keeping depth, direct light,
// motion, and the denoiser guides at camera resolution.
bool QuarterReceiver(HitInfo h)
{
    if (parity == 21u)
        return (hybridInfo.x & HybridDiffuseRate) && HybridMatte(h);
    return parity == 22u && CameraLoad() >= 6u && BroadDielectric(h) && h.t > 8.0;
}

bool ClassifyGlossy(uint index, HitInfo h, float3 direction, out float chance)
{
    uint seed = Hash(index ^ (frame*0x85ebca6bu));
    float3 f0, diffuse;
    bool coated;
    float film, specWeight;
    return SelectRasterLobe(h,h.worldNormal,direction,SharpFilmShare(h),seed,f0,diffuse,coated,film,specWeight,chance);
}

bool SharedDiffuseSample(uint2 p, uint2 owner, HitInfo h)
{
    uint i = owner.y*renderSize.x+owner.x;
    RasterSurface s = rasterSurfaces[p.y*renderSize.x+p.x];
    RasterSurface other = rasterSurfaces[i];
    if ((other.material.y & (1u<<31u)) || litComposite[owner].a <= 0.0 ||
        s.panes.x != 0x3fffffffu || other.panes.x != 0x3fffffffu ||
        RasterPaneDistance(s) > 0.0 || RasterPaneDistance(other) > 0.0 ||
        !CompatibleRasterFilter(s,other) || RefreshShadow(i)) return false;
    HitInfo neighbor = RasterMaterial(other);
    if (!QuarterReceiver(neighbor) || abs(neighbor.t-h.t) > max(0.025,0.008*h.t) ||
        dot(h.worldNormal,neighbor.worldNormal) < 0.97 || abs(h.roughness-neighbor.roughness) > 0.15)
        return false;
    // A PT representative may have selected a glossy job. Keep an
    // independent diffuse sample in that case, using the classifier RNG.
    if (parity == 22u)
    {
        RayDesc camera = CameraSegment(owner);
        float chance;
        if (ClassifyGlossy(i,neighbor,camera.Direction,chance)) return false;
    }
    return true;
}

// One job per pixel. Each tile groups both lobes by material and lobe
// axis octant. The two queues grow from opposite ends of one buffer.
groupshared uint classifyBins[32];
groupshared uint classifyOffsets[32];
groupshared uint classifySorted[64];

[numthreads(8,8,1)]
void ClassifyRasterBounce(uint3 tid : SV_DispatchThreadID, uint lane : SV_GroupIndex)
{
    if (lane < 32u) classifyBins[lane] = 0u;
    GroupMemoryBarrierWithGroupSync();

    uint2 p = tid.xy;
    bool active = false;
    bool glossy = false;
    uint bin = 0u;
    uint packed = 0u;
    if (all(p < renderSize))
    {
        if (frame&1u) momentsB[p] = 0.0;
        else momentsA[p] = 0.0;
        HitInfo h;
        uint period;
        uint steps = PrepareBounce(p,h,period);
        if (!steps)
        {
            if ((giMode & RasterGiMask) && RasterRepresentative(p)) ClearBounceCell(p);
        }
        else
        {
            active = true;
            uint index = p.y*renderSize.x+p.x;
            bool quarter = CameraLoad() >= 4u && (giMode & RasterNrd) && (giMode & RasterHistoryValid) &&
                QuarterReceiver(h) && !RefreshShadow(index);
            bool skip = false;
            if (quarter)
            {
                uint2 owner = RasterSamplePixel(p);
                bool due = period == 1u || (period == 2u && ((p.x^p.y^frame)&1u)==0u);
                [branch] if (!due && any(p != owner)) skip = SharedDiffuseSample(p,owner,h);
                if (skip) SamplingEvent(QuarterSkipped);
            }
            else
            {
                // Keep both lobes at full rate on sharp and coated surfaces.
                skip = !h.coatCode && !h.flakes && h.roughness >= 0.35 && (giMode & RasterNrd) && ((p.x ^ p.y ^ frame) & 1u) &&
                    !((giMode & RasterGiMask) && RasterRepresentative(p)) && !RefreshShadow(index);
            }
            if (skip)
            {
                active = false;
                StoreSignal(p, float4(0, 0, 0, MissingBounce));
                StoreSpecSignal(p,float4(0,0,0,MissingBounce));
            }
            else
            {
                RayDesc ray = CameraSegment(p);
                packed = index | (steps<<30u);
                float chance;
                glossy = ClassifyGlossy(index,h,ray.Direction,chance);
                if (chance == 1.0) SamplingEvent(ZeroDiffuseAvoided);
                // Sort by the lobe axis. Only the consuming shader samples the actual direction.
                float3 d = glossy ? reflect(ray.Direction,h.worldNormal) : h.worldNormal;
                uint oct = (d.x >= 0.0 ? 1u : 0u) | (d.y >= 0.0 ? 2u : 0u) | (d.z >= 0.0 ? 4u : 0u);
                // Lobe separation is mandatory for the two specialized consumers.
                uint materialBin = (h.metallic > 0.5 || h.roughness < 0.3) ? 8u : 0u;
                bin = (glossy ? 16u : 0u) | (CameraStudyEnabled(StudySkipMaterial) ? 0u : materialBin)
                    | (CameraStudyEnabled(StudySkipDirection) ? 0u : oct);
            }
        }
    }
    uint localRank = 0u;
    if (active)
        InterlockedAdd(classifyBins[bin], 1u, localRank);
    GroupMemoryBarrierWithGroupSync();

    if (lane == 0u)
    {
        uint dSum = 0u;
        [unroll] for (uint b = 0u; b < 16u; ++b) { classifyOffsets[b] = dSum; dSum += classifyBins[b]; }
        uint gSum = 0u;
        [unroll] for (uint b = 16u; b < 32u; ++b) { classifyOffsets[b] = dSum + gSum; gSum += classifyBins[b]; }
        uint baseD = 0u, baseG = 0u;
        if (dSum)
        {
            InterlockedAdd(rasterCounts[22u], dSum, baseD);
            GrowDispatch(firstArgs,0u,6u,baseD,baseD+dSum,(splitOptions.x&8u)!=0u);
        }
        if (gSum)
        {
            InterlockedAdd(rasterCounts[23u], gSum, baseG);
            GrowDispatch(firstArgs,3u,6u,baseG,baseG+gSum,(splitOptions.x&16u)!=0u);
        }
        classifyBins[0] = dSum;
        classifyBins[1] = gSum;
        classifyBins[2] = baseD;
        classifyBins[3] = baseG;
    }
    GroupMemoryBarrierWithGroupSync();

    if (active)
        classifySorted[classifyOffsets[bin] + localRank] = packed;
    GroupMemoryBarrierWithGroupSync();

    uint totalD = classifyBins[0];
    uint totalG = classifyBins[1];
    if (lane < totalD)
        rasterEndpoints[classifyBins[2] + lane] = classifySorted[lane];
    else if (lane < totalD + totalG)
        rasterEndpoints[renderSize.x*renderSize.y-1u-classifyBins[3]-(lane-totalD)] = classifySorted[lane];
}

#ifdef DXR_COMPACT_KIND
#ifdef DXR_SPLIT_FIRST
// Producers own traversal and BSDF sampling. Consumers publish history,
// reservoir writes and all continuation and water queue slots.
[numthreads(64,1,1)]
void IntersectFirst(uint3 tid : SV_DispatchThreadID)
{
    uint count = rasterCounts[DXR_COMPACT_KIND ? 23u : 22u];
    uint job = tid.x + tid.y*DispatchRow*64u;
    count = BatchCount(count);
    if (job >= count) return;
    job += dispatchIndex*splitOptions.w;
    uint record = rasterEndpoints[DXR_COMPACT_KIND ? renderSize.x*renderSize.y-1u-job : job];
    uint index = record & 0x3fffffffu;
    uint2 p = uint2(index%renderSize.x,index/renderSize.x);
    HitInfo h = RasterMaterial(rasterSurfaces[index]);
    RayDesc ray = CameraSegment(p);
    uint seed = Hash(index ^ (frame*0x85ebca6bu));
    float3 throughput = 1.0;
    float spread, confidence = 1.0;
    bool glossy;
    HitPacket packet = (HitPacket)0;
    packet.flags = PacketSkip;
    packet.record = record;
    GuideDraw draw;
    if (SampleRasterRay(h,h.worldNormal,index,0u,false,seed,throughput,ray,glossy,spread,confidence,draw))
    {
        float waterT;
        bool water = IntersectWater(ray,waterT);
        if (water) ray.TMax = waterT;
        uint geometryMask = BounceGeometryMask(glossy,spread);
        SurfaceHit endpoint;
        float3x4 transform;
        bool found = IntersectMaterial(ray,RAY_FLAG_NONE,false,glossy,endpoint,transform,geometryMask);
        packet = PackSurface(record,endpoint,found,water,ray.TMax);
#if DXR_COMPACT_KIND == 0
        // Only glossy rays can bend through panes. Keep full precision
        // and reuse their three displacement words on the diffuse queue.
        packet.shift = throughput;
#else
        StoreGlossySample(index,p,packet,ray,throughput,spread,confidence,seed);
#endif
        if (found) SamplingEvent(DXR_COMPACT_KIND ? 43u : 40u);
        else SamplingEvent(DXR_COMPACT_KIND ? 44u : 41u);
    }
    else SamplingEvent(DXR_COMPACT_KIND ? 45u : 42u);
    PublishHit(DXR_COMPACT_KIND ? FirstGlossyBins : FirstDiffuseBins,count,packet);
}
#endif

[numthreads(64,1,1)]
void TraceCompactedBounce(uint3 tid : SV_DispatchThreadID)
{
    uint count = rasterCounts[DXR_COMPACT_KIND ? 23u : 22u];
    uint job = tid.x + tid.y*DispatchRow*64u;
#ifdef DXR_SPLIT_FIRST
    if (job >= BatchCount(count)) return;
    uint packed = splitHits[job].record;
#else
    if (job >= count) return;
    uint packed = rasterEndpoints[DXR_COMPACT_KIND ? renderSize.x*renderSize.y-1u-job : job];
#endif
    uint index = packed & 0x3fffffffu;
    FinishRasterBounce(uint2(index%renderSize.x,index/renderSize.x),packed>>30u,job);
}
#endif

RayDesc ContinuationRay(PathState state, bool glossy)
{
    RayDesc ray;
    ray.Origin = state.origin;
    ray.Direction = UnpackOctUint(state.direction);
    ray.TMin = OriginBias(state.origin,0.0)*0.5;
    ray.TMax = min(maxRayDistance,glossy ? 64.0 : lerp(18.0,13.0,saturate(budgetPressure)));
    return ray;
}

[numthreads(64,1,1)]
void IntersectSecond(uint3 tid : SV_DispatchThreadID)
{
    uint job = tid.x + tid.y*DispatchRow*64u;
    uint total = BatchCount(rasterCounts[29u]);
    if (job >= total) return;
    uint record = continuations[dispatchIndex*splitOptions.w+job];
    RayDesc ray = ContinuationRay(pathStates[record & 0x00ffffffu], (record & (1u<<30u))!=0u);
    float waterT;
    bool water = IntersectWater(ray,waterT);
    if (water) ray.TMax = waterT;
    SurfaceHit surface;
    float3x4 transform;
    bool found = IntersectMaterial(ray,RAY_FLAG_NONE,true,false,surface,transform,WorldMask);
    if (found) SamplingEvent(22u);
    else SamplingEvent(23u);
    PublishHit(SecondBins,total,PackSurface(record,surface,found,water,ray.TMax));
}

#ifdef DXR_CONTINUATION
[numthreads(64,1,1)]
void TraceContinuation(uint3 tid : SV_DispatchThreadID)
{
    const uint k = DXR_CONTINUATION;
    uint job = tid.x + tid.y*DispatchRow*64u;
#ifdef DXR_SPLIT_SECOND
    if (job >= BatchCount(rasterCounts[29u])) return;
    uint record = splitHits[job].record;
#else
    if (job >= rasterCounts[k == 1u ? 29u : 33u]) return;
    uint record = k == 1u ? continuations[job] : rasterEndpoints[job];
#endif
    uint index = record & 0x00ffffffu;
    uint2 p = uint2(index%renderSize.x,index/renderSize.x);
    PathState state = pathStates[index];
    uint steps = 2u+((record>>29u)&1u);
    bool glossy = (record & (1u<<30u)) != 0u;
    bool specular = (record & (1u<<31u)) != 0u;
    float spread = PixelCone()+float((record>>24u)&31u)*(0.08/31.0);
    uint seed = Hash(index ^ (frame*0x85ebca6bu) ^ (k*0x51d7348du));
    RayDesc ray = ContinuationRay(state,glossy);
    uint2 cBits = state.weightCone;
    float confidence = float(((cBits.x>>15u)&1u)|((cBits.x>>30u)&2u)|
        ((cBits.y>>13u)&4u)|((cBits.y>>28u)&8u))/15.0;
    float4 packed = float4(UnpackHalf2(cBits.x & 0x7fff7fffu),UnpackHalf2(cBits.y & 0x7fff7fffu));
    float3 throughput = packed.xyz;
    float width = packed.w, reach;
    HitInfo hit;
    float4 signal = specular ? CurrentSpecSignal(p) : CurrentSignal(p);
    float3 sum = signal.rgb;
    float3 receiverNormal = 0.0;
    if (!glossy && (flags & FlagEmissive) && (flags & FlagHasEmissive))
        receiverNormal = UnpackOctNormal(CurrentMoments(p).zw);
    uint tailReceiver = 0u;
    if (CameraStudyEnabled(StudyDiffuseTail) && k == 1u && !glossy)
    {
        float4 scratch = CurrentMoments(p);
        receiverNormal = UnpackOctNormal(scratch.zw);
        if (scratch.x >= 1.0) tailReceiver = uint(scratch.x)+(uint(scratch.y)<<10u);
    }
    bool more = TraceSegment(ray,k,steps,glossy,specular,spread,width,confidence,false,p,
        0.0,receiverNormal,seed,throughput,sum,hit,reach,(GuideDraw)0,tailReceiver,job);
    if (!all(isfinite(sum)))
    {
        if (more) SamplingEvent(PtEndSignal);
        return;
    }
    signal.rgb = LimitRadiance(max(0.0,sum),BounceLimit());
    if (specular) StoreSpecSignal(p,signal);
    else StoreSignal(p,signal);
    if (k == 1u && more) QueueSegment(index,2u,steps,specular,glossy,hit,ray,throughput,width,spread,seed,confidence);
}
#endif

// Only surface radiance enters temporal history. Composite the current
// frame's layers once, after both the spatial and NRD resolve paths.
[numthreads(8,8,1)]
void AccumulateRaster(uint3 tid : SV_DispatchThreadID)
{
    uint2 p = tid.xy;
    if (any(p >= renderSize)) return;
    RasterSurface s = rasterSurfaces[p.y*renderSize.x+p.x];
    if (s.material.y & (1u<<31)) return;
    // The water dispatch has retired. Share its pixel list with clearcoat,
    // keeping the indirect arguments separate even on frames without water.
    if ((hybridInfo.x & HybridFilmRate) && (hybridInfo.x & HybridCensus) && (s.material.y & ((1u<<28u)|2048u)) == 2048u && asfloat(s.geometry.x)>0.0)
    {
        float candidate=FilmCandidate(RasterMaterial(s));
        if (candidate>0.0 && candidate<=0.08 && asfloat(s.geometry.x)>=28.0) FrameEvent(105u);
    }
    if ((hybridInfo.x & HybridFilm) && (s.material.y & ((1u<<28u)|2048u)) == 2048u &&
        asfloat(s.geometry.x) > 0.0 && SharpFilmShare(RasterMaterial(s)) > 0.0)
    {
        uint lanes = WaveActiveCountBits(true);
        uint offset = 0u;
        if (WaveIsFirstLane())
        {
            InterlockedAdd(rasterCounts[FilmJobs],lanes,offset);
            GrowDispatch(waterArgs,3u,6u,offset,offset+lanes,(splitOptions.x&4u)!=0u);
        }
        waterJobs[WaveReadLaneFirst(offset)+WavePrefixCountBits(true)] = p.y*renderSize.x+p.x;
    }
    RayDesc ray = CameraSegment(p);
    float4 signal = CurrentSignal(p);
    float3 bounce = signal.w < 0.0 ? 0.0 : signal.rgb;
    bool splitSpec = (giMode & RasterCompact) != 0u;
    float4 specSignal = splitSpec ? CurrentSpecSignal(p) : 0.0;
    float3 specBounce = (!splitSpec || specSignal.w < 0.0) ? 0.0 : specSignal.rgb;
    bool stable = litComposite[p].a > 0.0;
    float z = asfloat(s.geometry.x)*dot(worldToClip[3].xyz,ray.Direction);
    if (!all(isfinite(bounce))) bounce = 0.0;
    if (!all(isfinite(specBounce))) specBounce = 0.0;
    float3 filtered;
    float3 filteredSpec;
    bool refresh = RefreshShadow(p.y*renderSize.x+p.x);
    if (CameraOutput() == CameraValidity)
        WriteCameraOutput(p,float3(HasBounce(signal.w) ? 1.0 : 0.0,
            HasBounce(specSignal.w) ? 1.0 : 0.0,refresh ? 1.0 : 0.0));
    float2 endpointMotion = splitSpec ? CurrentMoments(p).xy : 0.0;
    // Diffuse tail tags occupy the otherwise unused virtual motion pair.
    // True endpoint deltas are strictly smaller than 0.25 UV.
    if (CameraStudyEnabled(StudyDiffuseTail) && endpointMotion.x >= 1.0) endpointMotion = 0.0;
    if (CameraStudyEnabled(StudySurfaceMotion)) endpointMotion = 0.0;
    [branch] if (hybridInfo.x & HybridCensus)
    {
        if (HasBounce(signal.w) && !any(bounce)) SamplingEvent(ValidBlackDiffuse);
        if (HasBounce(specSignal.w) && !any(specBounce)) SamplingEvent(ValidBlackSpecular);
        if (any(endpointMotion)) SamplingEvent(VirtualMotion);
        if (refresh) SamplingEvent(ForcedDisocclusion);
    }
    if (giMode & RasterNrd)
    {
        // RELAX shares one vector. Only steer it for specular-dominated surfaces.
        float2 rm = RasterRoughMetal(s);
        float influence = (1.0-smoothstep(0.10,0.35,FilteredRoughness(RasterMaterial(s))))*max(rm.y,
            smoothstep(0.5,2.0,RadiancePeak(specBounce)/max(0.01,RadiancePeak(bounce))));
        // Force a local disocclusion in the denoiser only. Preserve the
        // physical surface motion used by presentation and the next frame.
        nrdInMv[p] = refresh ? float2(2.0,2.0) : resolvedMotion[p]+endpointMotion*influence;
        // NRD RELAX handles its own temporal accumulation, antilag and disocclusion:
        // feed it raw per-frame demodulatable bounce without double temporal blending.
        filtered = (stable && signal.w < 0.0) ? signal.rgb : clamp(bounce, 0.0, 65504.0);
        filteredSpec = splitSpec ? ((stable && specSignal.w < 0.0) ? specSignal.rgb : clamp(specBounce, 0.0, 65504.0)) : 0.0;
        float2 lengths = float2(BounceDistance(signal.w),BounceDistance(specSignal.w));
        float4 meta = float4(lengths,HistorySurface(s,1.0));
        if (frame & 1u) momentsB[p] = meta;
        else momentsA[p] = meta;
        // Negative depth keeps holes out of reprojection and neighbor taps.
        float depth = stable ? z : 0.0;
        // An absent opposite lobe has length zero on disocclusion. Treat it
        // like a checkerboard hole, never as a measured black reflection.
        StoreSignal(p, float4(filtered, HasBounce(signal.w) ? depth : -depth));
        if (splitSpec) StoreSpecSignal(p, float4(filteredSpec, HasBounce(specSignal.w) ? depth : -depth));
    }
    else
    {
        filtered = RasterHistory(p,s,clamp(bounce,0.0,65504.0),z,stable,signal,refresh);
        filteredSpec = splitSpec ? RasterSpecHistory(p,s,clamp(specBounce,0.0,65504.0),z,stable,specSignal,endpointMotion,refresh) : 0.0;
    }
    if (!(giMode & RasterSpatial) && stable)
        litComposite[p] = float4(min(litComposite[p].rgb+filtered+filteredSpec,65504.0),1.0);
}

#include "dxrfilm.hlsli"

// Coverage already splits the camera path between pigment and background.
// Light the pigment at its own depth. A source inside a thin shell lights
// the reverse face, so offset the visibility ray towards the source.
float3 SheetDirectLight(float3 pos, float3 n, float travel)
{
    float bias = OriginBias(pos,travel);
    float3 irradiance = 0.0;
    float sunCos = dot(n,sunDirection);
    if (sunIntensity > 0.0 && abs(sunCos) > 0.0)
    {
        float3 origin = pos + n*(sunCos > 0.0 ? bias : -bias);
        float limit = min(maxRayDistance,120.0);
        if (!SecondaryShadow(origin,sunDirection,limit,0u,false,bias*0.5))
        {
            float3 sun = sunColor*sunIntensity*abs(sunCos)*CloudShadowAt(pos);
            if (!(qualityFlags & 2u))
                sun *= LightTransmission(origin,sunDirection,bias*0.5,min(8.0,limit));
            irradiance += sun;
        }
    }
    LightIterator it = BeginSurfaceLights(pos,true);
    uint id;
    [loop] while (NextLight(it,id))
    {
        LocalLight lamp = lights[id];
        LightSample(id,1u);
        float3 delta = lamp.position-pos;
        float d2 = dot(delta,delta);
        float range = 1.0-d2*lamp.inverseRadius*lamp.inverseRadius;
        if (range <= 0.0 || d2 <= bias*bias) continue;
        LightSample(id,2u);
        float3 dir = delta*rsqrt(d2);
        float3 side = dot(n,dir) >= 0.0 ? n : -n;
        if (lamp.flags & LightFlagFill)
        {
            irradiance += lamp.color*VisibleFill(id,lamp,range,dot(side,dir),pos,side,false);
            continue;
        }
        float power = DirectAttenuation(lamp,side,dir,RangeAttenuation(lamp,range));
        if (power <= 0.0) continue;
        LightSample(id,3u);
        float3 origin = pos+side*bias;
        delta = lamp.position-origin;
        float dist = length(delta);
        dir = delta/max(dist,1e-6);
        float limit = ShadowReach(dist,0.09);
        if (!SecondaryShadow(origin,dir,limit,1u,false,bias*0.5,id,98u))
        {
            float3 incoming = lamp.color*power*LightTransmission(origin,dir,bias*0.5,limit);
            if (any(incoming>0.0)) LightSample(id,7u);
            irradiance += incoming;
        }
        else LightSample(id,6u);
    }
    return irradiance;
}

void StoreRasterLayerGuide(uint2 p, LayerGuide guide, bool mirror)
{
    rasterMotion[p] = guide.velocity;
    // Keep physical depth for transmission and partially reflecting sheets.
    if (mirror && (giMode & RasterIndependent))
        rasterDepth[p] = saturate(farClip*(guide.depth-nearClip) /
            max(1e-6,guide.depth*(farClip-nearClip)));
    if (giMode & RasterExportGuides)
    {
        rasterDiffuseAlbedo[p] = float4(guide.diffuse,1.0);
        rasterSpecularAlbedo[p] = float4(guide.specular,1.0);
        rasterNormalRoughness[p] = float4(guide.normal,guide.roughness);
    }
}

// Separate closed media and planar insets from glass, water and fog so
// their full material and lighting paths do not share one driver pipeline.
[numthreads(8,8,1)]
void ResolveRasterOptics(uint3 tid : SV_DispatchThreadID)
{
    uint2 p = tid.xy;
    if (any(p >= renderSize)) return;
    uint index = p.y*renderSize.x+p.x;
    RasterSurface s = rasterSurfaces[index];
    if (s.material.y & (1u<<31)) return;
    float distanceHit = asfloat(s.geometry.x);
    bool solid = distanceHit > 0.0;
    bool water = (s.material.y & (1u<<28)) != 0u;
    if ((!solid || water) && !(passOptions.w & 4u)) return;
    RayDesc ray = CameraSegment(p);
    float horizonDepth = solid ? 0.0 : farHorizonTex[p].a;
    float reach = solid ? distanceHit : horizonDepth > 0.5 ? min(ray.TMax,horizonDepth) : ray.TMax;
    float3 colour;
    LayerGuide guide;
    if (!OpticalPrimary(p,ray.Direction,reach,colour,guide)) return;

    // Filter and film have consumed the original owner. Preserve full
    // distance precision for emitter clipping and leave physical depth intact.
    // Other shaded pixels have alpha 0 or 1. Composition consumes the tag.
    rasterSurfaces[index].material.z = asuint(reach);
    litComposite[p] = float4(clamp(colour,0.0,65504.0),-1.0);

    // A nearer sheet owns the mixed motion. Only a mirror with a virtual
    // guide needs the extra visibility check for foreground emission.
    float paneDist = RasterPaneDistance(s);
    [branch] if (guide.depth > 0.0 && (paneDist <= 0.0 || paneDist > reach))
    {
        float t;
        uint tag;
        ReflectionEmission(ray,reach,t,tag,0u,8u | StorefrontMask,false,true);
        if (t < 0.0) StoreRasterLayerGuide(p,guide,true);
    }
}

[numthreads(8,8,1)]
void CompositeRaster(uint3 tid : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint lane : SV_GroupIndex)
{
    uint2 liveWords = 0u;
    if ((giMode & RasterIndependent) && billboardCount)
    {
        RayDesc axis;
        float slope = BillboardCone(gid.xy*8u,8u,axis);
        uint mask = 0xffffffffu;
        if (giMode & RasterParticleBins) mask = billboardMasks[BillboardBase(gid.xy/8u)+lane];
        uint accepted = 0u;
        [loop] while (mask)
        {
            uint bit = firstbitlow(mask);
            mask &= mask-1u;
            uint id = lane*32u+bit;
            if (id >= billboardCount) break;
            if (BillboardVisible(id,axis,slope)) accepted |= 1u<<bit;
        }
        tileBillboards[lane] = accepted;
        if (lane < 2u) tileWords[lane] = 0u;
        GroupMemoryBarrierWithGroupSync();
        if (accepted) InterlockedOr(tileWords[lane >> 5u],1u << (lane & 31u));
        GroupMemoryBarrierWithGroupSync();
        liveWords = uint2(tileWords[0],tileWords[1]);
    }

    uint2 p = tid.xy;
    if (any(p >= renderSize)) return;
    RasterSurface s = rasterSurfaces[p.y*renderSize.x+p.x];
    if (s.material.y & (1u<<31)) return;
    HitInfo hit = RasterMaterial(s);
    bool solid = hit.t > 0.0;
    bool water = (s.material.y & (1u<<28)) != 0u;
    RayDesc ray = CameraSegment(p);
    float horizonDepth = solid ? 0.0 : farHorizonTex[p].a;
    float reach = solid ? hit.t : horizonDepth > 0.5 ? min(ray.TMax,horizonDepth) : ray.TMax;
    float4 base = litComposite[p];
    bool optical = base.a < 0.0;
    if (optical) reach = asfloat(s.material.z);
    float3 colour = base.rgb;
    // Keep camera-only multi-bounce fill out of the endpoint cache.
    if (parity == 22u && solid && !water && !hit.ticker)
    {
        float3 pos = ray.Origin+hit.t*ray.Direction;
        float floorScale = lerp(0.20,0.07,saturate(interiorFactor));
        float3 f0 = lerp(hit.specular.xxx,saturate(hit.albedo),hit.metallic);
        float3 hemi = hit.albedo*ambientColor*ambientScale*lerp(1.0,0.85,saturate(0.5-0.5*hit.worldNormal.z));
        const float cameraProbeWeight = 0.26;
        float3 cached = probeHistory ? cameraProbeWeight*saturate(hit.albedo)*CachedBounce(pos,hit.worldNormal) : 0.0;
        float3 multi = max(min(cached,hemi+hit.albedo*0.25),floorScale*(probeHistory ? 0.55 : 1.0)*hemi);
        float3 fill = multi*(1.0-f0)*(1.0-hit.metallic);
        if (CameraOutput() == CameraFill) WriteCameraOutput(p,fill);
        if (!optical) colour += fill;
    }
    {
        float t;
        uint tag;
        LayerGuide imageGuide = (LayerGuide)0;
        float4 emission = ReflectionEmission(ray,reach,t,tag,optical ? 0u : EmitterCoverOwner(hit),8u | StorefrontMask,false,true);
        float paneWeight = float((s.material.x>>20u)&1023u)/1023.0;
        paneWeight *= paneWeight;
        float paneDist = RasterPaneDistance(s);
        colour *= emission.a;
        if (optical && paneDist > reach)
        {
            paneDist = paneWeight = 0.0;
            colour *= PaneTransmission(ray,reach,8u | StorefrontMask);
        }
        float3 n = 0.0;
        if (paneDist > 0.0)
        {
            // Foreground transmission and reflection share a pixel. Only
            // let a dominant sheet replace the mixed motion calculated earlier.
            float3 transmission, pigment;
            UnpackPane(s.panes,transmission,pigment,n);
            float visibility = t > 0.0 && t < paneDist ? emission.a : 1.0;
            float3 irradiance = ambientColor*ambientScale;
            // Only index-matched pigment has coverage and zero interface reflection.
            [branch] if (paneWeight == 0.0 && visibility > 0.0 && any(pigment > 0.0))
                irradiance += SheetDirectLight(ray.Origin+paneDist*ray.Direction,n,paneDist);
            colour = colour*transmission + pigment*visibility*irradiance;
            paneWeight *= visibility;
        }
        if (paneWeight > 0.002 && paneDist > 0.0)
        {
            RayDesc glassRay;
            float3 panePos = ray.Origin + paneDist*ray.Direction;
            float paneBias = OriginBias(panePos,paneDist);
            glassRay.Origin = panePos + paneBias*n;
            glassRay.Direction = reflect(ray.Direction,n);
            // Low coverage scales radiance but nearby sheets can still
            // reflect bright geometry even at normal incidence.
            float fade = smoothstep(40.0,50.0,paneDist);
            float3 distant = 0.0;
            if (fade > 0.0 && glassRay.Direction.z > 0.0) distant = SkyRadiance(glassRay.Direction);
            if (fade >= 1.0)
            {
                if (CameraOutput() == CameraGlass) WriteCameraOutput(p,paneWeight*distant);
                colour += paneWeight * distant;
            }
            else
            {
                glassRay.TMin = 0.5*paneBias;
                glassRay.TMax = min(SharpReflectionRange,maxRayDistance);
                HitInfo other = (HitInfo)0;
                bool behindWater;
                SurfaceHit surface;
                float3x4 transform;
                bool found = IntersectSharp(glassRay,behindWater,surface,transform);
                if (found) found = EvaluateSharp(glassRay,paneDist,surface,transform,other);
                float glassReach = found ? other.t : glassRay.TMax;
                float3 radiance;
                if (found)
                    radiance = RebuiltLight(other,glassRay.Origin+other.paneOffset+other.t*glassRay.Direction,-glassRay.Direction,SurfaceLightOptions(true));
                else if (behindWater)
                {
                    SamplingEvent(GlassWater);
                    radiance = SharpWater(glassRay);
                }
                else radiance = glassRay.Direction.z > 0.0 ? SkyRadiance(glassRay.Direction) : 0.0;
                float gt;
                uint gtag;
                float4 gEmit = ReflectionEmission(glassRay,glassReach,gt,gtag,EmitterCoverOwner(other),8u | StorefrontMask);
                LayerGuide reflected;
                bool movingPane = (s.panes.y & ((s.panes.y & 1u) ? 0x80000000u : 2u)) != 0u;
                if (found && !movingPane)
                {
                    radiance = ResolveSpecularLayer(p,0xb6e035u,other,
                        glassRay.Origin+other.paneOffset+other.t*glassRay.Direction,panePos,n,panePos,n,
                        !gtag && gt < 0.0 && !any(other.paneOffset != 0.0),radiance,reflected);
                    if (paneWeight > 0.5 && reflected.depth > 0.0) imageGuide = reflected;
                }
                radiance = SharpSegment(glassRay,glassReach,found || behindWater,radiance,gEmit,gt,gtag);
                float3 glassReflection = paneWeight * lerp(radiance,distant,fade);
                if (CameraOutput() == CameraGlass) WriteCameraOutput(p,glassReflection);
                colour += glassReflection;
            }
        }
        if (imageGuide.depth > 0.0 && t < 0.0) StoreRasterLayerGuide(p,imageGuide,false);
        // A supplied background already includes its own aerial perspective.
        bool surface = optical || solid || water || horizonDepth > 0.5;
        float4 air = float4(0,0,0,1);
        if (surface || !HasCameraSky(p)) air = CameraAir(p,ray,reach,surface);
        colour *= air.a;
        if (t >= 0.0)
        {
            // Foreground emitters can sit well in front of a hazy skyline.
            float4 frontAir = air;
            if (heightFog.x > 0.0 && t+0.5 < reach)
                frontAir = CameraAir(p,ray,t,true);
            colour += emission.rgb*frontAir.a*PaneTransmission(ray,t,8u | StorefrontMask);
            air.rgb = lerp(frontAir.rgb,air.rgb,emission.a);
        }
        if (CameraOutput() == CameraMedium) WriteCameraOutput(p,air.rgb);
        colour += air.rgb;
        if (any(liveWords))
            RenderBillboards(ray,reach,liveWords,p,colour);
        [branch] if (giMode & RasterEffectLayer)
        {
            float4 fx = glassSceneColor[p];
            if (all(isfinite(fx)))
            {
                if ((hybridInfo.x & HybridCensus) && any(fx > 0.0)) FrameEvent(93u);
                colour = colour*(1.0-saturate(fx.a))+max(0.0,fx.rgb);
            }
        }
        // Visibility classified the camera once, before the UAV barrier.
        uint medium = rasterCounts[CameraWaterState];
        if ((giMode & RasterIndependent) && surfaceWetness.w > 0.35 && !water && medium == 0u)
            colour += RainStreaks(ray,reach);
        // Underwater absorption and animated seabed caustics when camera is submerged.
        [branch] if (medium == CameraSubmerged)
        {
            float eyeWater = asfloat(rasterCounts[CameraWaterLevel]);
            float3 hitPos = ray.Origin + ray.Direction * reach;
            if (solid && hitPos.z < eyeWater && hit.worldNormal.z > 0.1)
            {
                float c1 = sin(hitPos.x * 2.7 + waterTime * 1.9 + sin(hitPos.y * 2.1 - waterTime * 1.3));
                float c2 = cos(hitPos.y * 3.1 - waterTime * 2.2 + cos(hitPos.x * 2.4 + waterTime * 1.5));
                float caustic = pow(saturate(0.5 + 0.5 * c1 * c2), 4.0) * saturate(hit.worldNormal.z);
                float depthFade = exp((hitPos.z-eyeWater)*0.14);
                colour += hit.albedo * sunColor * sunIntensity * caustic * depthFade * 0.55;
            }
            float3 absorb = exp(-min(reach, 80.0) * float3(0.14, 0.065, 0.045));
            float3 scatter = float3(0.018, 0.075, 0.105) * (0.25 + 0.75 * saturate(sunDirection.z));
            colour = colour * absorb + scatter * (1.0 - absorb);
        }
    }
    if ((qualityFlags & 0x80000000u) && solid && !water)
    {
        uint code = (s.geometry.y & 3u) | ((s.geometry.y >> 14u) & 12u);
        float3 tint = code == 0u ? float3(0.35,0.35,0.35) : code == 1u ? float3(0.0,0.9,1.0) :
            code==13u ? float3(0.15,0.95,0.25) : code==14u ? float3(0.05,0.3,1.0) :
            code==15u ? float3(0.75,0.1,1.0) : float3(1.0,lerp(0.9,0.04,saturate((float(code)-2.0)/10.0)),0.02);
        colour = tint*(0.4+0.6*abs(dot(ray.Direction,hit.worldNormal)));
    }
    if ((giMode & RasterHud) && !(giMode & RasterPostFx))
    {
        float4 hud = hudOverlayTex[p];
        if (hud.a > 0.01 && any(hud.rgb > 0.002))
            colour = lerp(colour, hud.rgb, saturate(hud.a));
    }
    litComposite[p] = float4(all(isfinite(colour)) ? clamp(colour,0.0,65504.0) : 0.0,1.0);
}

float3 FilterSpecChannel(uint2 p, RasterSurface s, float3 n, float2 rm, float tolerance, float blur)
{
    if (!(giMode & RasterCompact)) return 0.0;
    float4 center = CurrentSpecSignal(p);
    if (!(center.w > 0.0)) return 0.0;
    float3 sum = center.rgb;
    float total = 1.0;
    float3 nSum = 0.0;
    float nWeight = 0.0;
    [unroll] for (uint j=0u; j<4u; ++j)
    {
        int2 d = int2((j&1u) ? 1 : -1,0);
        int2 q = int2(p) + ((j&2u) ? d.yx : d);
        if (any(q < 0) || any(q >= int2(renderSize))) continue;
        float4 tap = CurrentSpecSignal(uint2(q));
        float dz = abs(tap.w-center.w);
        if (tap.w <= 0.0 || dz >= tolerance) continue;
        RasterSurface other = rasterSurfaces[uint(q.y)*renderSize.x+uint(q.x)];
        if (!CompatibleRasterFilter(s,other)) continue;
        if ((other.material.y ^ s.material.y) & ~0xc0u) continue;
        float alignment = dot(n,UnpackOctUint(other.geometry.y));
        float2 delta = abs(rm-RasterRoughMetal(other));
        float weight = smoothstep(0.95,0.995,alignment)*(1.0-dz/tolerance)*
            saturate(1.0-6.0*max(delta.x,delta.y))*lerp(0.14,0.55,blur);
        nWeight += weight;
        nSum += weight*tap.rgb;
    }
    if (nWeight > 0.25)
    {
        float limit = max(RadiancePeak(nSum/nWeight)*lerp(4.0,2.25,saturate(blur)),0.15);
        sum = LimitRadiance(sum,limit);
    }
    return (sum+nSum)/(total+nWeight);
}

// Spatial taps read the completed temporal buffer (or scratch passes in
// 2/3-pass SVGF a-trous mode). The live temporal history texture stays unblurred.
[numthreads(8,8,1)]
void FilterRaster(uint3 tid : SV_DispatchThreadID)
{
    uint2 p = tid.xy;
    if (any(p >= renderSize)) return;
#if defined(DXR_FILTER_FINAL)
    float4 center = filterScratch[p];
    if (!(center.w > 0.0)) return;
#elif defined(DXR_FILTER_WIDE)
    float4 center = ScratchSignal(p);
    bool threePass = (giMode & RasterFinalFilter) != 0u;
    if (!(center.w > 0.0))
    {
        if (threePass) filterScratch[p] = 0.0;
        return;
    }
#else
    float4 center = CurrentSignal(p);
    bool twoPass = (giMode & RasterWideFilter) != 0u;
    if (!(center.w > 0.0))
    {
        if (twoPass) StoreScratchSignal(p,0.0);
        return;
    }
#endif
    RasterSurface s = rasterSurfaces[p.y*renderSize.x+p.x];
    float3 n = UnpackOctUint(s.geometry.y);
    float2 rm = RasterRoughMetal(s);
    float3 base = float3(UnpackHalf2(s.geometry.z),UnpackHalf2(s.geometry.w).x);
    bool splitSpec = (giMode & RasterCompact) != 0u;
    bool demod = (giMode & RasterDemod) != 0u && (splitSpec || rm.x >= 0.15) && rm.y < 0.5 && RadiancePeak(base) >= 0.04;
    float3 baseSafe = max(base,0.04);
    float3 centerDemod = demod ? center.rgb/baseSafe : center.rgb;
    float3 sum = centerDemod;
    float total = 1.0;
    float specBlur = smoothstep(0.05,0.50,FilteredRoughness(RasterMaterial(s)));
    float blur = splitSpec ? max(0.85, specBlur) : specBlur;
    float tolerance = max(0.035,0.006*center.w);
    float centerLuma = dot(centerDemod, float3(0.2126, 0.7152, 0.0722));
    // Temporal SVGF variance & history length: newly disoccluded pixels (histLen < 4)
    // automatically receive wider spatial variance tolerance to crush disocclusion noise.
    float tempSigma = 0.0;
    float disoccBoost = 1.0;
    if (giMode & RasterFinalFilter)
    {
        float4 mom = CurrentMoments(p);
        float baseL = max(dot(baseSafe, float3(0.2126, 0.7152, 0.0722)), 0.04);
        float rawVar = max(0.0, mom.y - mom.x * mom.x);
        tempSigma = sqrt(rawVar) / (demod ? baseL : 1.0);
        disoccBoost = lerp(2.0, 1.0, saturate(float(uint(mom.w) >> 6u) / 5.0));
    }
#if defined(DXR_FILTER_WIDE) || defined(DXR_FILTER_FINAL)
    const float diagonalWeight = 0.55;
#ifdef DXR_FILTER_FINAL
    const bool finalPass = true;
    static const int2 offsets[8] = {
        int2(4,0), int2(-4,0), int2(0,4), int2(0,-4),
        int2(8,8), int2(-8,8), int2(8,-8), int2(-8,-8)
    };
#else
    const bool finalPass = !threePass;
    static const int2 offsets[8] = {
        int2(2,0), int2(-2,0), int2(0,2), int2(0,-2),
        int2(4,4), int2(-4,4), int2(4,-4), int2(-4,-4)
    };
#endif
    if (!demod)
    {
        float3 nSum = center.rgb;
        float nW = 1.0;
        [unroll] for (uint j = 0u; j < 4u; ++j)
        {
            int2 q = int2(p) + offsets[j];
            if (any(q < 0) || any(q >= int2(renderSize))) continue;
#ifdef DXR_FILTER_FINAL
            float4 tap = filterScratch[uint2(q)];
#else
            float4 tap = ScratchSignal(uint2(q));
#endif
            float dz = abs(tap.w - center.w);
            if (tap.w <= 0.0 || dz >= tolerance) continue;
            RasterSurface other = rasterSurfaces[uint(q.y)*renderSize.x+uint(q.x)];
            if (!CompatibleRasterFilter(s,other)) continue;
            float alignment = dot(n, UnpackOctUint(other.geometry.y));
            float2 delta = abs(rm - RasterRoughMetal(other));
            float w = smoothstep(0.92, 0.995, alignment) * (1.0 - dz / tolerance) *
                saturate(1.0 - 5.0 * max(delta.x, delta.y)) * 0.65 * blur;
            nSum += tap.rgb * w;
            nW += w;
        }
        float3 filteredDark = min(nSum / nW, 65504.0);
        if (finalPass)
        {
            float3 specAdd = FilterSpecChannel(p,s,n,rm,tolerance,specBlur);
            float3 direct = litComposite[p].rgb;
            litComposite[p] = float4(min(direct+filteredDark+specAdd,65504.0),1.0);
        }
        else
            filterScratch[p] = float4(filteredDark, center.w);
        return;
    }
#else
    const float diagonalWeight = 0.45;
    const bool finalPass = !twoPass;
    static const int2 offsets[8] = {
        int2(1,0), int2(-1,0), int2(0,1), int2(0,-1),
        int2(2,2), int2(-2,2), int2(2,-2), int2(-2,-2)
    };
#endif
    // Keep moments, outlier rejection and range weights identical at every scale.
    if (demod)
    {
        float m1 = centerLuma, m2 = centerLuma * centerLuma, mCnt = 1.0;
        float3 tapVals[8];
        float tapGeomW[8];
        [unroll] for (uint j=0u; j<8u; ++j)
        {
            tapVals[j] = 0.0;
            tapGeomW[j] = 0.0;
            int2 q = int2(p) + offsets[j];
            if (any(q < 0) || any(q >= int2(renderSize))) continue;
#ifdef DXR_FILTER_FINAL
            float4 tap = filterScratch[uint2(q)];
#elif defined(DXR_FILTER_WIDE)
            float4 tap = ScratchSignal(uint2(q));
#else
            float4 tap = CurrentSignal(uint2(q));
#endif
            float dz = abs(tap.w-center.w);
            if (tap.w <= 0.0 || dz >= tolerance) continue;
            RasterSurface other = rasterSurfaces[uint(q.y)*renderSize.x+uint(q.x)];
            if (!CompatibleRasterFilter(s,other)) continue;
            float2 otherRm = RasterRoughMetal(other);
            if ((!splitSpec && otherRm.x < 0.15) || otherRm.y >= 0.5) continue;
            float alignment = dot(n,UnpackOctUint(other.geometry.y));
            float2 delta = abs(rm-otherRm);
            float3 albedo = float3(UnpackHalf2(other.geometry.z),UnpackHalf2(other.geometry.w).x);
            if (RadiancePeak(albedo) < 0.04) continue;
            float weight = smoothstep(0.9,0.995,alignment)*(1.0-dz/tolerance)*
                saturate(1.0-4.0*max(delta.x,delta.y));
            weight *= (j < 4u ? 0.85 : diagonalWeight)*blur;
            float3 v = tap.rgb / max(albedo, 0.04);
            float l = dot(v, float3(0.2126, 0.7152, 0.0722));
            tapVals[j] = v;
            tapGeomW[j] = weight;
            m1 += l; m2 += l * l; mCnt += 1.0;
        }
        float meanL = m1 / mCnt;
        float sigmaL = max(sqrt(max(0.0, m2 / mCnt - meanL * meanL)), tempSigma) * disoccBoost;
        float invSigma = 1.0 / max(0.22, 3.0 * sigmaL);
        float minL = max(0.0, meanL - 1.5 * sigmaL);
        float maxL = meanL + 2.5 * sigmaL + 0.15;
        if (centerLuma > maxL)
            sum *= maxL / max(centerLuma, 1e-4);
        else if (centerLuma < minL && mCnt >= 4.0)
        {
            sum *= 0.25;
            total = 0.25;
        }
        float refL = clamp(centerLuma, minL, maxL);
        [unroll] for (uint j2=0u; j2<8u; ++j2)
        {
            if (tapGeomW[j2] <= 0.0) continue;
            float l = dot(tapVals[j2], float3(0.2126, 0.7152, 0.0722));
            float w = tapGeomW[j2] * exp(-abs(l - refL) * invSigma);
            total += w;
            sum += w * tapVals[j2];
        }
        float3 filtered = (sum/total)*baseSafe;
        if (finalPass)
        {
            float3 direct = litComposite[p].rgb;
            litComposite[p] = float4(min(direct+filtered+FilterSpecChannel(p,s,n,rm,tolerance,specBlur),65504.0),1.0);
        }
#ifdef DXR_FILTER_WIDE
        else filterScratch[p] = float4(min(filtered,65504.0),center.w);
#elif !defined(DXR_FILTER_FINAL)
        else StoreScratchSignal(p,float4(min(filtered,65504.0),center.w));
#endif
        return;
    }
#if !defined(DXR_FILTER_WIDE) && !defined(DXR_FILTER_FINAL)
    float3 neighborSum = 0.0;
    float neighborWeight = 0.0;
    [unroll] for (uint j=0u; j<4u; ++j)
    {
        int2 d = int2((j&1u) ? 1 : -1,0);
        int2 q = int2(p) + ((j&2u) ? d.yx : d);
        if (any(q < 0) || any(q >= int2(renderSize))) continue;
        float4 tap = CurrentSignal(uint2(q));
        float dz = abs(tap.w-center.w);
        if (tap.w <= 0.0 || dz >= tolerance) continue;
        RasterSurface other = rasterSurfaces[uint(q.y)*renderSize.x+uint(q.x)];
        if (!CompatibleRasterFilter(s,other)) continue;
        if ((other.material.y ^ s.material.y) & ~0xc0u) continue;
        if (!(giMode & RasterBounceCache) && other.material.z != s.material.z) continue;
        float alignment = dot(n,UnpackOctUint(other.geometry.y));
        float2 delta = abs(rm-RasterRoughMetal(other));
        float3 albedo = float3(UnpackHalf2(other.geometry.z),UnpackHalf2(other.geometry.w).x);
        float alignWeight = (giMode & RasterDemod) ? smoothstep(0.94,0.99,alignment) : smoothstep(0.95,0.998,alignment);
        float weight = alignWeight*(1.0-dz/tolerance)*
            saturate(1.0-6.0*max(delta.x,delta.y))*saturate(1.0-4.0*RadiancePeak(abs(base-albedo)));
        weight *= (giMode & RasterDemod) ? lerp(0.18,0.7,blur) : lerp(0.04,0.65,blur);
        neighborWeight += weight;
        neighborSum += weight*tap.rgb;
    }
    if ((giMode & RasterDemod) && neighborWeight > 0.25)
    {
        float3 avg = neighborSum/neighborWeight;
        sum = min(sum,max(avg*2.5,0.15));
    }
    total += neighborWeight;
    sum += neighborSum;
    if (twoPass) StoreScratchSignal(p,float4(min(sum/total,65504.0),center.w));
    else
    {
        float3 direct = litComposite[p].rgb;
        litComposite[p] = float4(min(direct+sum/total+FilterSpecChannel(p,s,n,rm,tolerance,specBlur),65504.0),1.0);
    }
#endif
}

// Universal 2-pass HDR PostFX (Bloom + Auto-Exposure + LDS Motion Blur & far DoF)
// reusing the dead opposite history texture as scratch (zero extra VRAM).
#ifdef DXR_POSTFX_COMBINE
groupshared float3 postFxTileRgb[12][12];
groupshared float postFxTileDist[12][12];
#endif
[numthreads(8,8,1)]
void PostFxRaster(uint3 tid : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID)
{
    uint2 p = tid.xy;
#ifdef DXR_POSTFX_COMBINE
    uint2 groupOrigin = tid.xy - gtid.xy;
    uint linearId = gtid.y * 8u + gtid.x;
    for (uint idx = linearId; idx < 144u; idx += 64u)
    {
        uint ly = idx / 12u;
        uint lx = idx % 12u;
        int2 src = clamp(int2(groupOrigin) + int2(lx, ly) - int2(2, 2), int2(0, 0), int2(renderSize) - 1);
        postFxTileRgb[ly][lx] = filterScratch[uint2(src)].rgb;
        postFxTileDist[ly][lx] = asfloat(rasterSurfaces[uint(src.y) * renderSize.x + uint(src.x)].geometry.x);
    }
    GroupMemoryBarrierWithGroupSync();
    if (any(p >= renderSize)) return;
    // Multi-scale Dual-Kawase tent bloom (spans 1..27 px radius) + wide local log-luminance for local tone mapping.
    static const int2 taps[17] = {
        int2(0,0),
        int2(2,0), int2(-2,0), int2(0,2), int2(0,-2),
        int2(5,5), int2(-5,5), int2(5,-5), int2(-5,-5),
        int2(12,0), int2(-12,0), int2(0,12), int2(0,-12),
        int2(22,22), int2(-22,22), int2(22,-22), int2(-22,-22)
    };
    static const float weights[17] = {
        0.16,
        0.085, 0.085, 0.085, 0.085,
        0.065, 0.065, 0.065, 0.065,
        0.04,  0.04,  0.04,  0.04,
        0.02,  0.02,  0.02,  0.02
    };
    float3 bloom = 0.0;
    float localLogSum = 0.0;
    float localLogW = 0.0;
    [unroll] for (uint k=0u; k<17u; ++k)
    {
        int2 q = clamp(int2(p) + taps[k], int2(0,0), int2(renderSize) - 1);
        float4 sTap = ScratchSignal(uint2(q));
        bloom += sTap.rgb * weights[k];
        if (k >= 5u)
        {
            localLogSum += sTap.w * weights[k];
            localLogW += weights[k];
        }
    }
    int2 c = int2(gtid.xy) + int2(2, 2);
    float3 base = postFxTileRgb[c.y][c.x];
    float centerDist = postFxTileDist[c.y][c.x];
    // Per-pixel camera + object motion blur inside the shared 12x12 tile.
    float2 vel = resolvedMotion[p] * float2(renderSize) + previousJitter - jitter;
    float speed = length(vel);
    if (speed > 1.5 && speed < 96.0)
    {
        float2 stepDir = (vel / speed) * min(speed * 0.22, 2.0);
        float3 mbSum = base;
        float mbW = 1.0;
        [unroll] for (int s = -2; s <= 2; ++s)
        {
            if (s == 0) continue;
            int2 q = clamp(int2(round(float2(c) + stepDir * (float(s) * 0.5))), int2(0, 0), int2(11, 11));
            float qDist = postFxTileDist[q.y][q.x];
            if (centerDist > 0.0 && qDist > 0.0 && (qDist < centerDist * 0.7 || qDist > centerDist * 1.35)) continue;
            mbSum += postFxTileRgb[q.y][q.x];
            mbW += 1.0;
        }
        float mbBlend = saturate((speed - 1.5) / 6.0) * 0.6;
        base = lerp(base, mbSum / mbW, mbBlend);
    }
    // Heat haze distortion near bright emissive/fire hotspots inside the 12x12 tile.
    float bloomLuma = dot(bloom, float3(0.2126, 0.7152, 0.0722));
    if (bloomLuma > 0.9 && centerDist > 0.5 && centerDist < 45.0)
    {
        float wave = sin(float(p.y) * 0.18 - waterTime * 12.0 + float(p.x) * 0.07);
        int2 hq = clamp(c + int2(int(round(wave * 1.5)), -1), int2(0, 0), int2(11, 11));
        base = lerp(base, postFxTileRgb[hq.y][hq.x], saturate((bloomLuma - 0.9) * 0.35));
    }
    // Screen-space rain droplets on camera lens when outdoors in rain.
    if (surfaceWetness.w > 0.35 && interiorFactor < 0.5 && EyePosition().z > 0.0)
    {
        float2 uv = (float2(p) + 0.5) / float2(renderSize);
        float2 cell = uv * float2(18.0, 10.0);
        float2 cid = floor(cell);
        float h = SkyHash(cid + float2(7.3, 19.1));
        float dropY = frac(cell.y + waterTime * (0.28 + 0.25 * h) + h * 11.0);
        float2 d = float2(frac(cell.x) - (0.3 + 0.4 * SkyHash(cid + 31.7)), dropY - 0.5) * float2(1.0, 1.8);
        float r2 = dot(d, d);
        if (h > 0.72 && r2 < 0.045)
        {
            float2 refractOff = d * (18.0 * (1.0 - r2 / 0.045));
            int2 rq = clamp(c + int2(round(refractOff)), int2(0, 0), int2(11, 11));
            float dropAlpha = smoothstep(0.045, 0.012, r2) * smoothstep(0.35, 0.85, surfaceWetness.w) * (1.0 - interiorFactor);
            base = lerp(base, postFxTileRgb[rq.y][rq.x] * 1.06, dropAlpha * 0.75);
        }
    }
    // Cinematic + far-distance Depth of Field (foreground-protected via tile depth).
    float farCoc = centerDist > 90.0 ? saturate((centerDist - 90.0) / 180.0) * 0.35 : 0.0;
    float cineCoc = (dofFocus > 0.1 && dofStrength > 0.01 && centerDist > 0.1)
        ? saturate(abs(centerDist - dofFocus) / max(dofFocus * 0.85, 2.0)) * dofStrength : 0.0;
    float coc = max(farCoc, cineCoc);
    if (coc > 0.02)
    {
        static const int2 dofOff[4] = { int2(1,1), int2(-1,1), int2(1,-1), int2(-1,-1) };
        float3 dofSum = base;
        float dofW = 1.0;
        [unroll] for (uint d = 0u; d < 4u; ++d)
        {
            int2 q = c + dofOff[d];
            float qDist = postFxTileDist[q.y][q.x];
            if (cineCoc > farCoc || qDist > 75.0)
            {
                dofSum += postFxTileRgb[q.y][q.x];
                dofW += 1.0;
            }
        }
        base = lerp(base, dofSum / dofW, coc);
    }
    float adapt = 1.0;
    float globalAvgLog = -1.5;
    uint samples = rasterCounts[25u];
    if (samples > 16u)
    {
        globalAvgLog = float(rasterCounts[24u]) / (float(samples) * 256.0) - 8.0;
        float avgLuma = exp2(globalAvgLog);
        adapt = lerp(1.0, clamp(0.38 / max(avgLuma, 0.04), 0.82, 1.85), 0.35);
    }
    // Local tone mapping: gently lift deep alleys and tame bright skies relative to global exposure.
    if (float(localLogW) > 1e-4)
    {
        float localLog = float(localLogSum) / float(localLogW);
        float localGain = clamp(exp2((globalAvgLog - localLog) * 0.18), 0.86, 1.22);
        adapt *= localGain;
    }
    float3 finalRgb = (base + bloom * postFxGrade.z) * adapt;
    // Subtle scotopic Purkinje blue-shift in deep night shadows.
    if (nightEmission > 0.2)
    {
        float rawLuma = dot(finalRgb, float3(0.2126, 0.7152, 0.0722));
        float purk = (1.0 - smoothstep(0.015, 0.095, rawLuma)) * saturate((nightEmission - 0.2) * 1.25) * 0.22;
        if (purk > 0.001)
        {
            float scotopic = dot(finalRgb, float3(0.08, 0.42, 0.50));
            finalRgb = lerp(finalRgb, scotopic * float3(0.72, 0.88, 1.18), purk);
        }
    }
    // Host-driven color grading: tint, desaturation, linear mid-grey contrast, vignette & screen fade.
    finalRgb *= postFxScreen.xyz;
    float luma = dot(finalRgb, float3(0.2126, 0.7152, 0.0722));
    finalRgb = lerp(finalRgb, luma.xxx, postFxGrade.x);
    finalRgb = 0.18 * pow(max(finalRgb * (1.0 / 0.18), 1e-6), clamp(postFxGrade.y, 0.75, 1.25));
    // AgX-inspired chromatic highlight rolloff above 1.2 linear: prevents harsh RGB channel
    // clipping on bright neon signs, headlights and sunsets while leaving midtones untouched.
    float hiPeak = RadiancePeak(finalRgb);
    if (hiPeak > 1.2)
    {
        static const float3x3 agxInset = float3x3(
            0.84247906, 0.07843360, 0.07922375,
            0.04232824, 0.87846864, 0.07916613,
            0.04237565, 0.07843360, 0.87914297);
        float roll = saturate((hiPeak - 1.2) / (hiPeak + 3.5));
        float3 inset = mul(agxInset, finalRgb);
        float compressed = 1.2 + (hiPeak - 1.2) / (1.0 + (hiPeak - 1.2) * 0.22);
        finalRgb = lerp(finalRgb, inset * (compressed / max(RadiancePeak(inset), 1e-4)), roll);
    }
    if (!all(isfinite(finalRgb))) finalRgb = 0.0;
    if (postFxScreen.w > 0.001)
    {
        float2 ndc = (float2(p) + 0.5) / float2(renderSize) * 2.0 - 1.0;
        float edge = smoothstep(0.45, 1.35, length(ndc));
        float3 vigColor = float3(0.45, 0.02, 0.02);
        finalRgb = lerp(finalRgb, vigColor * max(luma, 0.15), edge * postFxScreen.w);
    }
    finalRgb *= (1.0 - saturate(postFxGrade.w));
    if (giMode & RasterHud)
    {
        float4 hud = hudOverlayTex[p];
        if (hud.a > 0.01 && any(hud.rgb > 0.002))
            finalRgb = lerp(finalRgb, hud.rgb, saturate(hud.a));
    }
    litComposite[p] = float4(min(finalRgb, 65504.0), 1.0);
#else
    if (any(p >= renderSize)) return;
    // Filtering has finished. Snapshot HDR for the overlapping combine tiles.
    filterScratch[p] = litComposite[p];
    // 13-tap Karis-weighted firefly-suppressing bloom prefilter + local log-luminance.
    static const int2 taps[13] = {
        int2(0,0),
        int2(1,0), int2(-1,0), int2(0,1), int2(0,-1),
        int2(2,2), int2(-2,2), int2(2,-2), int2(-2,-2),
        int2(4,0), int2(-4,0), int2(0,4), int2(0,-4)
    };
    static const float tw[13] = {
        0.20,
        0.10, 0.10, 0.10, 0.10,
        0.06, 0.06, 0.06, 0.06,
        0.04, 0.04, 0.04, 0.04
    };
    float3 acc = 0.0;
    float wSum = 0.0;
    float centerLuma = 0.0;
    float localLuma = 0.0;
    [unroll] for (uint k=0u; k<13u; ++k)
    {
        int2 q = clamp(int2(p) + taps[k], int2(0,0), int2(renderSize) - 1);
        float3 c = min(litComposite[uint2(q)].rgb, 16.0);
        float luma = dot(c, float3(0.2126, 0.7152, 0.0722));
        if (k == 0u) centerLuma = luma;
        float tk = tw[k];
        localLuma += luma * tk;
        float knee = max(0.0, luma - 1.15) / max(luma, 1e-4);
        float karis = tk / (1.0 + luma * 0.65);
        acc += c * (knee * karis);
        wSum += karis;
    }
    acc /= max(wSum, 1e-4);
    if (((p.x | p.y) & 7u) == 0u)
    {
        uint qLog = uint(round(clamp(log2(max(centerLuma, 0.01)) + 8.0, 0.0, 16.0) * 256.0));
        uint waveSum = WaveActiveSum(qLog);
        uint waveCnt = WaveActiveCountBits(true);
        if (WaveIsFirstLane())
        {
            InterlockedAdd(rasterCounts[24u], waveSum);
            InterlockedAdd(rasterCounts[25u], waveCnt);
        }
    }
    float localLog = clamp(log2(max(localLuma, 0.01)), -8.0, 8.0);
    StoreScratchSignal(p, float4(acc, localLog));
#endif
}

#include "dxrnrd.hlsli"
