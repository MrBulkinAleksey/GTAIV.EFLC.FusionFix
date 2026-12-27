// Closed, consistently wound boundaries are separate from thin sheet
// transmission. Traversal order is unspecified, so commit one nearest
// boundary per iteration before changing the active medium.
uint DominantMedium(uint4 activeMedia)
{
    return max(max(activeMedia.x,activeMedia.y),max(activeMedia.z,activeMedia.w));
}

uint MediumAddress(uint entry)
{
    return ((entry & 0x00ffffffu)-1u)*MetaStride;
}

float MediumIndex(uint entry)
{
    if (!entry) return 1.0;
    return float(instanceMeta.Load(MediumAddress(entry)+MetaMeshSlot)&4095u)*0.001;
}

bool RefractMedia(inout RayDesc ray, bool knownOpaque, out float firstT, out float3 throughput, out float3 reflected,
    out SurfaceHit endpoint, out bool resolved)
{
    // Only a query including WorldMask can certify a sky miss. Leave the
    // endpoint unresolved on overflow or invalid medium transitions.
    endpoint = (SurfaceHit)0;
    resolved = false;
    firstT = 0.0;
    throughput = 1.0;
    reflected = 0.0;
    uint4 activeMedia = 0u;
    [loop] for (uint stepId=0u; stepId<12u; ++stepId)
    {
        if (ray.TMax <= ray.TMin) break;
        bool hasHit = false;
        float t = ray.TMax;
        uint id = 0u, hitPrim = 0u;
        bool hitFront = false;
        float2 hitBary = 0.0;
        float3 hitLocal = 0.0;
        float3x4 hitObjectToWorld = (float3x4)0;
        const uint stepMask = 0x80u | ((stepId || !knownOpaque) ? WorldMask : 0u);
        const uint mediaPasses = (passOptions.w & HasDynamicScene) ? 2u : 1u;
        RayDesc stepRay = ray;
        [loop] for (uint passIdx = 0u; passIdx < mediaPasses; ++passIdx)
        {
            RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
            // The camera already knows the first opaque distance.
            if (passIdx == 0u) q.TraceRayInline(scene,RAY_FLAG_NONE,stepMask,stepRay);
            else q.TraceRayInline(dynamicScene,RAY_FLAG_NONE,stepMask,stepRay);
            while (q.Proceed())
            {
                if (q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE) continue;
                uint candId = q.CandidateInstanceID();
                if (instanceMeta.Load(candId*MetaStride+MetaExtraFlags) & 8u)
                    q.CommitNonOpaqueTriangleHit();
                else if (AcceptCandidateAlpha(candId,q.CandidatePrimitiveIndex(),q.CandidateTriangleBarycentrics(),
                    ray.Direction,q.CandidateTriangleRayT())) q.CommitNonOpaqueTriangleHit();
            }
            if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
            {
                hasHit = true;
                t = q.CommittedRayT();
                stepRay.TMax = t;
                id = q.CommittedInstanceID();
                hitPrim = q.CommittedPrimitiveIndex();
                hitFront = q.CommittedTriangleFrontFace();
                hitBary = q.CommittedTriangleBarycentrics();
                hitLocal = mul(q.CommittedWorldToObject3x4(),float4(ray.Origin+ray.Direction*t,1));
                hitObjectToWorld = q.CommittedObjectToWorld3x4();
            }
        }
        if (!hasHit)
        {
            if (any(activeMedia)) return false;
            resolved = stepId != 0u || !knownOpaque;
            break;
        }
        uint before = DominantMedium(activeMedia);
        if (before)
        {
            float3 transmittance = UnpackRgba8(instanceMeta.Load(MediumAddress(before)+MetaAlbedoAndFlags)).rgb;
            throughput *= pow(max(transmittance,1e-6),t);
        }
        uint address = id*MetaStride;
        if (!(instanceMeta.Load(address+MetaExtraFlags)&8u))
        {
            // The final segment already used the same mask and cutout test
            // as IntersectMaterial with pane bending disabled.
            endpoint.instanceId = id;
            endpoint.primitiveId = hitPrim;
            endpoint.front = hitFront;
            endpoint.t = t;
            endpoint.bary = hitBary;
            endpoint.local = hitLocal;
            resolved = true;
            break;
        }
        if (!stepId) firstT = t;
        uint code = instanceMeta.Load(address+MetaMeshSlot);
        uint entry = (((code>>16u)&255u)<<24u) | (id+1u);
        uint4 proposed = activeMedia;
        bool leaving = any(activeMedia == entry);
        if (!leaving && all(activeMedia != 0u)) return false;
        [unroll] for (uint j=0u; j<4u; ++j)
        {
            if (activeMedia[j] == (leaving ? entry : 0u))
            {
                proposed[j] = leaving ? 0u : entry;
                break;
            }
        }
        uint after = DominantMedium(proposed);
        float3 n = TriangleNormal(instanceMeta.Load(address)+hitPrim,
            hitObjectToWorld,ray.Direction);
        float3 pos = ray.Origin+t*ray.Direction;
        float3 next = ray.Direction;
        bool tir = false;
        if (before != after)
        {
            float ni = MediumIndex(before), nt = MediumIndex(after);
            if (abs(ni-nt) > 0.0001)
            {
                next = refract(ray.Direction,n,ni/nt);
                float3 reflectedDir = reflect(ray.Direction,n);
                tir = dot(next,next) < 0.5;
                if (tir) next = reflectedDir;
                else
                {
                    float cosine = saturate(ni > nt ? -dot(n,next) : -dot(n,ray.Direction));
                    float r = (ni-nt)/(ni+nt);
                    float fresnel = lerp(r*r,1.0,pow(1.0-cosine,5.0));
                    // Bound the secondary branch while tracing transmission
                    // and total internal reflection through actual boundaries.
                    reflected += throughput*fresnel*SkyRadiance(reflectedDir);
                    throughput *= 1.0-fresnel;
                }
            }
        }
        if (!tir) activeMedia = proposed;
        float bias = OriginBias(pos,t);
        ray.Origin = pos+n*(tir ? bias : -bias);
        ray.Direction = normalize(next);
        ray.TMin = 0.5*bias;
        ray.TMax = stepId ? ray.TMax-t : max(1.0,maxRayDistance);
        if (ray.TMax <= ray.TMin) return false;
        if (stepId == 11u && any(activeMedia)) return false;
    }
    return firstT > 0.0 && all(isfinite(ray.Direction));
}
