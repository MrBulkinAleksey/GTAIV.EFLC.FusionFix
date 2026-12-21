// Thin panes have their own TLAS mask. Multiplicative absorption is independent
// of candidate order. A pane behind the first opaque surface cannot colour it.
struct VehiclePane
{
    uint instanceId;
    float t;
    float3 normal;
    float weight;
    float2 optics; // thickness and IOR of the nearest sheet
    float3 diffuse; // premultiplied surface reflectance
    float4 motion;
};

// Only a reflected pane that owns the depth guide needs previous geometry.
static const float PaneBounceLimit = 5.0;
static const float PaneBounceMin = 0.002;
static const float PaneMotionMin = 0.5;

float3 PanePigment(uint address, uint primitiveId, float2 bary, float3 colour)
{
    uint colorBase = instanceMeta.Load(address+MetaColorOffset);
    uint surfaceFlags = instanceMeta.Load(address+MetaSurface);
    if (colorBase && !(surfaceFlags & (4u | 128u)))
    {
        uint3 c = surfaceUvs.Load3(colorBase*4u + primitiveId*12u);
        colour *= UnpackRgba8(c.x).rgb*(1.0-bary.x-bary.y) +
                  UnpackRgba8(c.y).rgb*bary.x + UnpackRgba8(c.z).rgb*bary.y;
    }
    if (surfaceFlags & 64u) colour *= UnpackRgba8(instanceMeta.Load(address+MetaTint)).rgb;
    return saturate(colour);
}

float3 PaneDiffuseLight(float3 diffuse, float paneT, float sourceT, float sourceTransmission)
{
    float visibility = sourceT > 0.0 && sourceT < paneT ? sourceTransmission : 1.0;
    return diffuse*ambientColor*ambientScale*visibility;
}

static const float PaneMinCoverage = 0.005;

bool RigidPane(uint address)
{
    return (instanceMeta.Load(address + MetaAlbedoAndFlags) & 0x04000000u) != 0u;
}

float4 PaneTexel(uint address, uint primitiveId, float2 bary)
{
    uint slot = instanceMeta.Load(address + MetaDiffuseTexSlot);
    if (!slot) return float4(0.7,0.83,0.88,0.22);
    uint uvBase = instanceMeta.Load(address + MetaUvOffset);
    return SampleTextureRGBA(slot,SurfaceUV(uvBase,primitiveId,float3(1.0-bary.x-bary.y,bary)));
}

float3 PaneNormal(uint address, uint primitiveId, float2 bary, float3x4 transform, float3 direction, bool smoothPane)
{
    float3 face = TriangleNormal(instanceMeta.Load(address)+primitiveId,transform,direction);
    if (!smoothPane) return face;
    float3 n = ShadingNormal(CornerNormalOffset(address),primitiveId,bary,transform,direction,face,0.5);
    // Keep the reflection above the actual sheet near silhouettes.
    return dot(reflect(direction,n),face) > 0.0 ? n : face;
}

// Gather transmission to the endpoint and an optional nearer emitter in
// one traversal. A far pane can arrive before any of the near candidates.
float3 TracePaneLayers(RayDesc ray, float limit, uint mask, bool captureVehicle, out VehiclePane pane,
    float sourceLimit, out float3 sourceTint, bool captureDiffuse = false,
    float motionThreshold = 1.0)
{
    pane = (VehiclePane)0;
    sourceTint = 1.0;
    ray.TMax = min(ray.TMax, limit);
    if (ray.TMax <= ray.TMin) return 1.0;
    if (!(mask & ~PaneMask) && EmptySegment(ray,0u)) return 1.0;
    RayQuery<RAY_FLAG_FORCE_NON_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    q.TraceRayInline(paneScene, RAY_FLAG_NONE, mask, ray);
    float3 through = 1.0;
    bool capture = captureVehicle || captureDiffuse;
    bool complete = false, sourceComplete = sourceLimit <= 0.0;
    while (q.Proceed())
    {
        if (q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE) continue;
        bool beforeSource = !sourceComplete && q.CandidateTriangleRayT() <= sourceLimit;
        // Traversal order is arbitrary. Even an extinguished path can
        // still encounter a nearer reflective sheet.
        if (complete && !beforeSource && (!capture || (pane.t > 0.0 && q.CandidateTriangleRayT() >= pane.t))) continue;
        uint address = q.CandidateInstanceID() * MetaStride;
        float4 texel = PaneTexel(address,q.CandidatePrimitiveIndex(),q.CandidateTriangleBarycentrics());
        // Each candidate is a thin sheet. Incidence increases both the
        // optical thickness of the tint and reflection at the interface.
        float coverage = saturate(texel.a);
        if (coverage <= PaneMinCoverage) continue;
        const bool rigid = RigidPane(address);
        bool eligiblePane = captureVehicle && rigid;
        float3 normal = PaneNormal(address,q.CandidatePrimitiveIndex(),q.CandidateTriangleBarycentrics(),
            q.CandidateObjectToWorld3x4(),ray.Direction,eligiblePane);
        float cosine = saturate(-dot(ray.Direction,normal));
        float4 optics = PaneOptics(address,rigid);
        float cosInside = sqrt(max(0.01,1.0 - (1.0-cosine*cosine)/(optics.y*optics.y)));
        float fresnel = PaneFresnel(cosine, optics.y);
        // A pigmented sheet reflects at the front interface even over
        // clear parts of the print. Split the remaining energy between
        // diffuse pigment and the clear two-interface path.
        bool pigmented = optics.w > 0.0;
        float sheetReflection = PaneSheetReflection(fresnel);
        float3 attenuation;
        if (pigmented)
            attenuation = (1.0-coverage)*(1.0-sheetReflection);
        else
        {
            float3 tint = pow(0.55 + 0.45*saturate(texel.rgb), optics.z/cosInside);
            attenuation = lerp(1.0, tint*(1.0-sheetReflection), coverage);
        }
        // The transmission already pays for both interfaces. Return the
        // reflected share of the nearest pane to the camera or paint ray.
        if ((eligiblePane || captureDiffuse) && (pane.t == 0.0 || q.CandidateTriangleRayT() < pane.t))
        {
            pane.instanceId = q.CandidateInstanceID();
            pane.t = q.CandidateTriangleRayT();
            pane.normal = normal;
            pane.optics = optics.xy;
            pane.weight = eligiblePane ? (pigmented ? lerp(sheetReflection,fresnel,coverage) : coverage*sheetReflection) : 0.0;
            pane.motion = 0;
            // Opacity and the distance fade can only reduce the final weight.
            [branch] if (pane.t < PaneBounceLimit && pane.weight > motionThreshold)
            {
                uint2 stamp = instanceMeta.Load2(address + MetaMotionFrame);
                if (stamp.x == frame && (stamp.y & 1u))
                {
                    float3 world = ray.Origin + pane.t * ray.Direction;
                    float3 objectPoint = mul(q.CandidateWorldToObject3x4(), float4(world,1));
                    float4 local = float4(PreviousPose(objectPoint,instanceMeta.Load(address+MetaPoseDeltaOffset),
                        q.CandidatePrimitiveIndex(),q.CandidateTriangleBarycentrics()),1);
                    float3 prev = float3(dot(asfloat(instanceMeta.Load4(address+MetaPrevious)),local),
                        dot(asfloat(instanceMeta.Load4(address+MetaPrevious+16u)),local), dot(asfloat(instanceMeta.Load4(address+MetaPrevious+32u)),local));
                    float3 delta = prev - world;
                    if (dot(delta,delta) < 64.0) pane.motion = float4(delta,1);
                }
            }
            pane.diffuse = 0.0;
            if (pigmented)
                pane.diffuse = PanePigment(address,q.CandidatePrimitiveIndex(),q.CandidateTriangleBarycentrics(),
                    texel.rgb) * (coverage*(1.0-fresnel));
        }
        if (!complete)
        {
            through *= attenuation;
            complete = RadiancePeak(through) < 0.001;
        }
        if (beforeSource)
        {
            sourceTint *= attenuation;
            sourceComplete = RadiancePeak(sourceTint) < 0.001;
        }
        if (complete && sourceComplete && !capture) break;
    }
    return through;
}

float3 TracePanes(RayDesc ray, float limit, uint mask, bool captureVehicle, out VehiclePane pane)
{
    float3 unused;
    return TracePaneLayers(ray,limit,mask,captureVehicle,pane,0.0,unused);
}

float3 PaneTransmission(RayDesc ray, float limit, uint mask)
{
    VehiclePane unused;
    return TracePanes(ray, limit, mask, false, unused);
}

float3 PaneTransmission(RayDesc ray, float limit)
{
    return PaneTransmission(ray,limit,ThinPaneMask);
}

// The caller filters the common path to the nearest source. Start at the
// next representable positive distance so a shared endpoint is tinted once.
float3 BetweenEmitters(RayDesc ray, float nearT, float farT, uint mask)
{
    ray.TMin = asfloat(asuint(nearT) + 1u);
    ray.TMax = min(ray.TMax,farT);
    if (mask == 0u || ray.TMax <= ray.TMin) return 1.0;
    return PaneTransmission(ray,ray.TMax,mask);
}

float3 PanePair(RayDesc ray, float reach, float source, float transmission, uint mask, out float3 sourceTint,
    out float3 surfaceLight)
{
    // Opaque coverage hides the background. The emission pass already
    // filtered the intervals between visible sources.
    if (transmission == 0.0 && source > 0.0) reach = min(reach,source);
    VehiclePane pane;
    bool separate = source > 0.0 && source < reach;
    float3 through = TracePaneLayers(ray,reach,mask,false,pane,separate ? source : 0.0,sourceTint,true);
    surfaceLight = PaneDiffuseLight(pane.diffuse,pane.t,source,transmission);
    if (!separate) sourceTint = through;
    return through;
}

// Side rays only need the nearest covered rigid sheet. Commit all eligible
// instances so a closer windshield on another vehicle still rejects the probe.
float FocusSideNormal(RayDesc ray, VehiclePane center, out float3 normal)
{
    normal = 0.0;
    if (EmptySegment(ray,0u)) return 0.0;
    RayQuery<RAY_FLAG_FORCE_NON_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    q.TraceRayInline(paneScene,RAY_FLAG_NONE,ThinPaneMask,ray);
    while (q.Proceed())
    {
        if (q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE) continue;
        uint address = q.CandidateInstanceID()*MetaStride;
        if (!RigidPane(address)) continue;
        float alpha = PaneTexel(address,q.CandidatePrimitiveIndex(),q.CandidateTriangleBarycentrics()).a;
        if (saturate(alpha) <= PaneMinCoverage) continue;
        q.CommitNonOpaqueTriangleHit();
    }
    if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT) return 0.0;
    float separation = abs(q.CommittedRayT()-center.t);
    if (q.CommittedInstanceID() != center.instanceId || separation >= GlassFocusTolerance) return 0.0;
    normal = PaneNormal(center.instanceId*MetaStride,q.CommittedPrimitiveIndex(),q.CommittedTriangleBarycentrics(),
        q.CommittedObjectToWorld3x4(),ray.Direction,true);
    return GlassFocusAgreement(separation,dot(center.normal,normal));
}

// Estimate the change in beam area across a curved windshield. Flat
// panes have constant lateral displacement and exactly unit gain.
float3 SunThroughGlass(RayDesc ray)
{
    bool focus = !(qualityFlags & DisableGlassFocus) && budgetPressure < 0.35;
    VehiclePane center;
    float3 transmission = TracePanes(ray,ray.TMax,ThinPaneMask,focus,center);
    float rangeWeight = GlassFocusRange(center.t);
    if (center.t <= ray.TMin || rangeWeight <= 0.0 || center.weight < 0.003) return transmission;
    float agreement = 1.0;
    float3 d = ray.Direction;
    float3 u = normalize(cross(abs(d.z)<0.95 ? float3(0,0,1) : float3(0,1,0),d));
    float3 v = cross(d,u);
    float2 optics = center.optics;
    float3 shift = GlassExitOffset(d,center.normal,optics);
    float3 basis[2] = {u,v};
    float3 dx = u, dy = v;
    [loop] for (uint j=0u; j<2u; ++j)
    {
        RayDesc side = ray;
        side.Origin += 0.045*basis[j];
        side.TMax = min(ray.TMax,center.t+GlassFocusTolerance);
        float3 normal;
        agreement = min(agreement,FocusSideNormal(side,center,normal));
        if (agreement <= 0.0) return transmission;
        float3 change = (GlassExitOffset(d,normal,optics)-shift)/0.045;
        if (j == 0u) dx += change;
        else dy += change;
    }
    float area = dot(cross(dx,dy),d);
    float weight = saturate(center.weight*12.0) * rangeWeight * agreement;
    return transmission * lerp(1.0,rcp(clamp(area,0.87,1.15)),weight);
}
