// One sample on a disk perpendicular to the light direction. Penumbra width
// grows with the distance between the blocker and receiver.
float3 LightDisk(float3 dir, inout uint state)
{
    const float3 tangent = normalize(cross(abs(dir.z) < 0.95 ? float3(0,0,1) : float3(0,1,0), dir));
    const float phi = Random(state) * 6.2831853;
    return (tangent * cos(phi) + cross(dir, tangent) * sin(phi)) * sqrt(Random(state));
}

// A single jittered visibility test multiplies the whole HDR pixel, including
// reflections. Use the lamp centre so a static receiver has stable visibility.
float BlockedPower(float3 origin, float3 target, float power)
{
    if (power < 0.002) return 0.0;
    const float3 delta = target - origin;
    const float distance = length(delta);
    if (distance <= 0.4) return 0.0;
    return TraceShadowAny(origin, delta / distance, distance - 0.35) ? power : 0.0;
}

// Even texels hold the lower halves of two lamp hints. Odd texels hold
// the sun hint and both high pairs.
RWTexture2D<uint> shadowBlockers : register(u30);

bool InsideShadowFace(float3 s, float3 e1, float3 e2, float3 q, float3 dir, float det, float limit, out float t)
{
    float3 h = cross(s,e1);
    float3 uvT = float3(dot(s,q),dot(h,dir),dot(h,e2))/det;
    t = uvT.z;
    // Leave grazing rays, shared edges and endpoints to hardware.
    return all(uvT.xy > 0.01) && uvT.x+uvT.y < 0.99 && uvT.z > 0.055 && uvT.z < limit-0.015;
}

// The key is only a hint. Test a real, currently opaque triangle against
// this frame's finite segment. Even a reused instance index is safe because
// both geometry and transform come from the current TLAS metadata.
bool OccludesSpan(uint key, float3 origin, float3 dir, float limit,
    bool checkEnd, float3 endOrigin, out bool coversSpan, out float distanceHit)
{
    distanceHit = limit;
    coversSpan = false;
    if (!key || !LiveMetaRow((key-1u)/4u,sceneMetadataBounds)) return false;
    uint address = ((key-1u)/4u) * MetaStride;
    uint offset = instanceMeta.Load(address+MetaBlockerInfo) >> 1u;
    if (!offset) return false;
    uint p = (offset + ((key-1u)&3u)*9u) * 4u;
    float3 a = asfloat(surfaceUvs.Load3(p));
    float3 b = asfloat(surfaceUvs.Load3(p+12u));
    float3 c = asfloat(surfaceUvs.Load3(p+24u));
    float3x4 m = float3x4(asfloat(instanceMeta.Load4(address+MetaCurrent)),
        asfloat(instanceMeta.Load4(address+MetaCurrent+16u)),asfloat(instanceMeta.Load4(address+MetaCurrent+32u)));
    float3 e1 = mul(m,float4(b-a,0)), e2 = mul(m,float4(c-a,0));
    float3 q = cross(dir,e2);
    float det = dot(e1,q);
    if (det*det < max(1e-10,0.000225*dot(e1,e1)*dot(e2,e2))) return false;
    float3 vertex = mul(m,float4(a,1));
    if (!InsideShadowFace(origin-vertex,e1,e2,q,dir,det,limit,distanceHit)) return false;
    float unused;
    TrackBlocker((key-1u)/4u);
    if (checkEnd) coversSpan = InsideShadowFace(endOrigin-vertex,e1,e2,q,dir,det,limit,unused);
    return true;
}

bool OccludesSegment(uint key, float3 origin, float3 dir, float limit)
{
    bool unused;
    float t;
    return OccludesSpan(key,origin,dir,limit,false,origin,unused,t);
}

// The sun has a fixed direction and reach throughout this column. The
// barycentrics and intersection distance are affine in the ray origin.
// Two interior hits on the same opaque face certify the interval between
// them, even though the depth slices are spaced quadratically.
bool FogSunBlocked(float3 p, float3 view, float limit, uint k, uint slices,
    inout uint hint, inout uint coveredThrough)
{
    if (disabledOptimizations & DisableFogBlockers) return TraceShadowAny(p,sunDirection,limit);
    CountEvent(42);
    if (k <= coveredThrough)
    {
        CountEvent(43);
        return true;
    }
    if (hint)
    {
        uint last = min(k + 3u,slices);
        float start = 96.0 * float((last-1u)*(last-1u)) / float(slices*slices);
        float endDistance = 96.0 * float(last*last) / float(slices*slices);
        float3 endOrigin = EyePosition() + view * (0.5 * (start + endDistance));
        bool covered;
        float spanDistance;
        if (OccludesSpan(hint,p,sunDirection,limit,last > k,endOrigin,covered,spanDistance))
        {
            if (covered) coveredThrough = last;
            CountEvent(43);
            return true;
        }
    }
    bool building;
    return QueryBlocker(p,sunDirection,limit,building,hint);
}

bool LocalShadowSegment(inout uint key, float3 origin, float3 dir, float limit, bool allowHint = true)
{
    if (allowHint && blockerCount)
    {
        CountEvent(40);
        if (OccludesSegment(key,origin,dir,limit))
        {
            CountEvent(41);
            return true;
        }
    }
    // Share one inline ray query across both modes.
    bool building;
    return QueryBlocker(origin,dir,limit,building,key);
}

bool SunShadowSegment(inout uint hint, float3 origin, float3 dir, float limit, out bool building)
{
    // Previous visibility alone never proves a hit here. The jittered sun
    // segment must cross a current opaque face, even after camera motion.
    CountEvent(44);
    if (hint)
    {
        if (OccludesSegment(hint, origin, dir, limit))
        {
            CountEvent(45);
            building = (instanceMeta.Load(((hint - 1u) / 4u) * MetaStride + MetaBlockerInfo) & 1u) != 0u;
            return true;
        }
    }
    // A disoccluded receiver can borrow a wall from the reflection pass.
    // Revalidate against current geometry even for a retained static cluster.
    uint cluster = blockerCount ? ClusterOffset(origin) : 0u;
    uint sharedKey = 0u;
    if (cluster)
    {
        InterlockedOr(sharedLightGrid[cluster+7u],0u,sharedKey);
        if (sharedKey != hint && OccludesSegment(sharedKey,origin,dir,limit))
        {
            CountEvent(45);
            building = (instanceMeta.Load(((sharedKey-1u)/4u)*MetaStride+MetaBlockerInfo) & 1u) != 0u;
            hint = sharedKey;
            return true;
        }
    }
    const bool useWorld = blockerCount && gridState && !(qualityFlags & DisableWorldBlockers);
    const uint worldSlot = SunHintIndex(origin);
    uint cached = 0u;
    if (useWorld)
    {
        InterlockedOr(sharedLightGrid[worldSlot], 0u, cached);
        if (cached != hint && cached != sharedKey && OccludesSegment(cached, origin, dir, limit))
        {
            building = (instanceMeta.Load(((cached-1u)/4u)*MetaStride+MetaBlockerInfo) & 1u) != 0u;
            hint = cached;
            CountEvent(45);
            CountEvent(61);
            return true;
        }
    }
    uint key;
    bool blocked = QueryBlocker(origin, dir, limit, building, key);
    if (useWorld && building && key && cached != key)
    {
        uint unused;
        InterlockedCompareExchange(sharedLightGrid[worldSlot], cached, key, unused);
    }
    if (cluster && building && key)
    {
        uint unused;
        InterlockedCompareExchange(sharedLightGrid[cluster+7u],0u,key,unused);
    }
    hint = key;
    return blocked;
}
