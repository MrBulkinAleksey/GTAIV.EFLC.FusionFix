// One word per active pixel. The host owns the depth and the final specular
// weight. The scene supplies an independent normal and confirms coverage.
// Bits 0..21 are an octahedral normal, 22..29 roughness, 30..31 consumers.
RWStructuredBuffer<uint> rasterSurfaces : register(u36);
static const uint FlagReflections = 1u << 24;

uint2 LightingPixel(uint2 cell)
{
    return min(cell * 2u + uint2(frame & 1u, (frame >> 1) & 1u), renderSize - 1u);
}

uint SurfaceIndex(uint2 p) { return p.y * renderSize.x + p.x; }

float3 ReceiverNormal(uint packed, float3 host)
{
    float2 oct = float2(packed & 2047u, (packed >> 11u) & 2047u);
    float3 sceneNormal = UnpackOctNormal(oct * (2.0/2047.0) - 1.0);
    // Preserve the host normal map. Pull extreme perturbations back towards
    // the actual triangle to avoid launching shadow rays below the surface.
    float alignment = dot(host, sceneNormal);
    return normalize(host + sceneNormal * max(0.0, 0.85 - alignment));
}

float ReceiverGlossRoughness(uint packed)
{
    return float((packed >> 22u) & 255u) / 255.0;
}

uint ResolveVisibility(uint2 p, bool sharedMask)
{
    const bool lighting = (flags & (FlagSunShadows | FlagLocalShadows | FlagAmbientOcclusion |
        FlagDiffuseGI | FlagEmissive | FlagProbes)) && all(p == LightingPixel(p >> 1u));
    if (!lighting && !(flags & FlagReflections)) return 0u;
    if (waterFlags && waterGuide[p].z > 0.0) return 0u;
    bool valid;
    float3 relative = RelativeWorldAt(int2(p),valid);
    float d2 = dot(relative, relative);
    if (!valid || !(d2 > 0.0001 && d2 < 10000.0)) return 0u;
    float distanceToEye = sqrt(d2);
    const uint possible = ReceiverMask(distanceToEye,budgetPressure,(flags & FlagReflections) != 0u,lighting);
    if (!possible) return 0u;
    float3 host = DecodeGBufferNormal(gbufferNormal[p]);
    if (dot(host, relative) > 0.0) host = -host;

    uint consumers = 0u;
    float rough = 0.0;
    if (possible & ReflectSurface)
    {
        bool reflective;
        rough = ReceiverRoughness(gbufferSpecular[p],host,reflective);
        if (reflective)
        {
            CountEvent(9);
            bool covered;
            if (sharedMask) covered = SharedSsrSkip(p);
            else covered = IsSsrSkipped(p);
            if (covered) CountEvent(1);
            else consumers |= ReflectSurface;
        }
    }
    if (possible & LightSurface)
    {
        bool sun = (flags & FlagSunShadows) && sunIntensity > 0.0 && dot(host,sunDirection) > 0.0;
        bool local = (flags & FlagLocalShadows) && lightCount != 0u;
        if (sun || local || (flags & (FlagAmbientOcclusion | FlagDiffuseGI | FlagEmissive | FlagProbes)))
            consumers |= LightSurface;
    }
    if (!consumers) return 0u;

    // The host has already resolved visibility. Only query its depth interval
    // in the existing TLAS. Reuse the same alpha and vertex-normal streams
    // as reflections without decoding albedo, emission or the full BSDF.
    CountEvent(64);
    float radius = ReceiverTolerance(distanceToEye);
    RayDesc ray;
    ray.Origin = EyePosition();
    ray.Direction = relative / distanceToEye;
    ray.TMin = max(0.001, distanceToEye - radius);
    ray.TMax = distanceToEye + radius;
    SurfaceHit surface;
    float3x4 transform;
    if (!IntersectMaterial(ray,RAY_FLAG_NONE,false,false,surface,transform,CameraMask)) return 0u;
    uint address = surface.instanceId * MetaStride;
    uint triangleId = instanceMeta.Load(address) + surface.primitiveId;
    float3 face = TriangleNormal(triangleId,transform,ray.Direction);
    uint offset = instanceMeta.Load(address + MetaMotionAndNormals) >> 1u;
    float3 n = ShadingNormal(offset,surface.primitiveId,surface.bary,transform,ray.Direction,face,0.0);
    if (!(dot(n,host) > 0.45)) return 0u;
    CountEvent(65);
    uint2 oct = uint2(round(saturate(PackOctNormal(n)*0.5+0.5)*2047.0));
    return consumers | (uint(round(rough*255.0)) << 22u) | (oct.y << 11u) | oct.x;
}

// A screen hit needs a continuous front-to-back crossing, a small metric
// residual and a facing surface. Give ambiguous edges and misses to DXR.
bool ScreenContact(float3 start, float3 dir, float reach, out uint2 samplePixel, out float travel)
{
    samplePixel = 0u;
    travel = 0.0;
    float lastGap = 0.0;
    [loop] for (uint i = 1u; i <= 8u; ++i)
    {
        float t = reach * (float(i*i) / 64.0);
        float3 at = start + dir*t;
        float4 clip = mul(worldToClip, float4(at,0.0));
        if (clip.w <= 0.01) return false;
        float2 uv = clip.xy / clip.w * float2(0.5,-0.5) + 0.5;
        int2 q = int2(floor(uv * float2(renderSize) + jitter));
        if (any(q < 1) || any(q+1 >= int2(renderSize))) return false;
        bool valid;
        float3 seen = RelativeWorldAt(q,valid);
        if (!valid) return false;
        float gap = dot(worldToClip[3].xyz,seen) - clip.w;
        if (gap <= 0.0)
        {
            float thickness = clamp(0.003*clip.w,0.018,0.065);
            if (lastGap <= 0.0 || -gap > thickness || t < 0.09) return false;
            if (waterFlags && waterGuide[q].z > 0.0) return false;
            float3 n = DecodeGBufferNormal(gbufferNormal[q]);
            if (dot(n,seen) > 0.0) n = -n;
            if (dot(n,dir) >= -0.15) return false;
            samplePixel = uint2(q);
            travel = t;
            return true;
        }
        lastGap = gap;
    }
    return false;
}
