// Bounded two-proposal reservoir at the second diffuse receiver. Only
// fresh vertices enter the next bank, so a selected path cannot recirculate.
uint TailReceiver(HitInfo h, uint k, bool previousGlossy, uint index)
{
    if (!CameraStudyEnabled(StudyDiffuseTail) || k != 1u ||
        !h.staticBuilding || !BroadDielectric(h,TailMinimumRoughness(h.family)) || !h.faceOct ||
        dot(h.worldNormal,RayFace(h)) < 0.995) return 0u;
    // A rough glossy prefix keeps this frame's GGX direction, PDF and
    // throughput. Only the following cosine link can change. Its primary
    // roughness excludes every surface that uses the virtual motion pair.
    if (previousGlossy)
    {
        if (!CameraStudyEnabled(StudyGlossyPrefix)) return 0u;
        RasterSurface s = rasterSurfaces[index];
        HitInfo primary = RasterMaterial(s);
        if (!primary.staticBuilding || primary.dynamic || primary.coatCode || primary.flakes ||
            primary.foliage || primary.ticker || primary.vehicleOwner || RasterPaneDistance(s)>0.0 ||
            FilteredRoughness(primary) < 0.45 || any(h.paneOffset != 0.0)) return 0u;
    }
    // Reserve one bit for the prefix type. Zero means no proposal.
    return 1u+(Hash(h.triangleKey ^ Hash(h.meshKey))&0x7ffffu)+(previousGlossy ? 0x80000u : 0u);
}

float3 ReconnectTail(uint receiver, uint targetInstance, uint2 pixel, float3 n, RayDesc ray, HitInfo h,
    float3 fresh, uint seed, out float4 connection)
{
    connection = 0.0;
    if (!receiver || !(giMode & RasterWorldCache) || !BroadDielectric(h,TailMinimumRoughness(h.family)) ||
        !h.staticBuilding || !h.faceOct || h.t < 0.25 || any(h.paneOffset != 0.0) ||
        !all(isfinite(fresh)) || any(fresh < 0.0) || any(abs(resolvedMotion[pixel]*float2(renderSize))>0.25))
        return fresh;
    float3 vertex = ray.Origin+ray.Direction*h.t;
    float geometry = GiGeometry(n,ray.Direction,RayFace(h),h.t*h.t);
    if (geometry < 1e-5) return fresh;
    bool changed;
    uint revision = DiffuseRevision(ray.Origin,changed);
    if (changed) return fresh;
    uint key = max(1u,RadianceKey(int3(floor(ray.Origin*4.0)),revision ^ Hash(receiver),n,true));
    uint stamp = DiffuseRevision(vertex,changed);
    if (changed) return fresh;
    uint slot = (key % (StudyBankRecords/4u))*4u;
    uint address = WorldCacheBytes/16u+(frame&1u)*StudyBankRecords+slot;
    uint old = WorldCacheBytes/16u+((frame^1u)&1u)*StudyBankRecords+slot;
    uint prior;
    InterlockedExchange(worldBounce[address].w,frame,prior);
    if (prior != frame)
    {
        worldBounce[address].xyz = uint3(key,asuint(geometry),h.faceOct);
        worldBounce[address+1u] = uint4(asuint(vertex),stamp);
        worldBounce[address+2u] = uint4(asuint(fresh),h.triangleKey);
        worldBounce[address+3u] = uint4(asuint(ray.Origin),targetInstance);
        SamplingEvent(TailStored);
    }
    uint4 header = worldBounce[old];
    if (header.w != frame-1u || header.x != key) return fresh;
    uint4 origin = worldBounce[old+3u];
    float3 shift = asfloat(origin.xyz)-ray.Origin;
    if (dot(shift,shift)>0.01 || abs(dot(n,shift))>0.005) return fresh;
    uint4 target = worldBounce[old+1u];
    float3 at = asfloat(target.xyz);
    if (DiffuseRevision(at,changed) != target.w || changed) return fresh;
    float3 delta = at-ray.Origin;
    float d2 = dot(delta,delta);
    if (d2 < 0.0625 || d2 > ray.TMax*ray.TMax) return fresh;
    float3 direction = delta*rsqrt(d2);
    float jacobian = TailJacobian(asfloat(header.y),GiGeometry(n,direction,UnpackOctUint(header.z),d2));
    if (!(jacobian > 0.0)) return fresh;

    // The camera-to-receiver prefix was traced this frame. Retest the
    // shifted link, including alpha-tested blockers and the exact triangle.
    SamplingEvent(TailTested);
    if (receiver > 0x80000u) SamplingEvent(GlossyTailTest);
    float distanceHit = sqrt(d2);
    float tolerance = 2.0*OriginBias(at,distanceHit);
    RayDesc link = ray;
    link.Direction = direction;
    link.TMax = distanceHit+tolerance;
    float water;
    if (IntersectWater(link,water) && water < distanceHit) return fresh;
    SurfaceHit surface;
    float3x4 transform;
    if (!IntersectMaterial(link,RAY_FLAG_NONE,true,false,surface,transform,WorldMask) ||
        surface.moving || abs(surface.t-distanceHit)>tolerance) return fresh;
    // Triangle offsets are shared by all placements of a BLAS. Reject a
    // different instance even when its primitive and distance coincide.
    if (surface.instanceId != origin.w) return fresh;
    uint4 previous = worldBounce[old+2u];
    if (instanceMeta.Load(surface.instanceId*MetaStride)+surface.primitiveId != previous.w) return fresh;
    SamplingEvent(TailVisible);
    float3 history = asfloat(previous.xyz);
    float a = RadiancePeak(fresh), b = RadiancePeak(history);
    float total = a+b*jacobian;
    if (!(total > 0.0) || !isfinite(total)) return fresh;
    uint rng = Hash(seed ^ 0x7d3475a1u);
    if (b > 0.0 && (a == 0.0 || Random(rng)*total < b*jacobian))
    {
        // TraceSegment evaluates pane, emissive coverage and air transmission
        // along this connection without replacing fresh in-scattering.
        connection = float4(direction,distanceHit);
        SamplingEvent(TailAccepted);
        if (receiver > 0x80000u) SamplingEvent(GlossyTailHit);
        return (history/b)*(0.5*total);
    }
    return (fresh/a)*(0.5*total);
}
