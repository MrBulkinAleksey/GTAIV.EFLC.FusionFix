// Thin panes have their own TLAS mask. Multiplicative absorption is independent
// of candidate order. A pane behind the first opaque surface cannot colour it.
struct VehiclePane
{
    uint instanceId;
    float t;
    float3 normal;
    float weight;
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

// Gather transmission to the endpoint and an optional nearer emitter in
// one traversal. A far pane can arrive before any of the near candidates.
float3 TracePaneLayers(RayDesc ray, float limit, uint mask, bool captureVehicle, out VehiclePane pane,
    bool captureAll, float sourceLimit, out float3 sourceTint, bool captureDiffuse = false,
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
    bool capture = captureAll || captureVehicle || captureDiffuse;
    bool complete = false, sourceComplete = sourceLimit <= 0.0;
    while (q.Proceed())
    {
        if (q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE) continue;
        bool beforeSource = !sourceComplete && q.CandidateTriangleRayT() <= sourceLimit;
        // Traversal order is arbitrary. Even an extinguished path can
        // still encounter a nearer reflective sheet.
        if (complete && !beforeSource && (!capture || (pane.t > 0.0 && q.CandidateTriangleRayT() >= pane.t))) continue;
        uint address = q.CandidateInstanceID() * MetaStride;
        uint slot = instanceMeta.Load(address + MetaDiffuseTexSlot);
        float4 texel = float4(0.7,0.83,0.88,0.22);
        if (slot)
        {
            uint uvBase = instanceMeta.Load(address + MetaUvOffset);
            float2 b = q.CandidateTriangleBarycentrics();
            texel = SampleTextureRGBA(slot, SurfaceUV(uvBase,q.CandidatePrimitiveIndex(),float3(1.0-b.x-b.y,b)));
        }
        // Each candidate is a thin sheet. Incidence increases both the
        // optical thickness of the tint and reflection at the interface.
        float coverage = saturate(texel.a);
        if (coverage <= 0.005) continue;
        uint tri = instanceMeta.Load(address) + q.CandidatePrimitiveIndex();
        float3 normal = TriangleNormal(tri,q.CandidateObjectToWorld3x4(),ray.Direction);
        const bool rigid = (instanceMeta.Load(address + MetaAlbedoAndFlags) & 0x04000000u) != 0u;
        bool eligiblePane = captureAll || (captureVehicle && rigid);
        if (eligiblePane)
        {
            float3 smoothN = ShadingNormal(CornerNormalOffset(address),q.CandidatePrimitiveIndex(),
                q.CandidateTriangleBarycentrics(),q.CandidateObjectToWorld3x4(),ray.Direction,normal,0.5);
            // Keep the reflection above the actual sheet near silhouettes.
            if (dot(reflect(ray.Direction,smoothN),normal) > 0.0) normal = smoothN;
        }
        float cosine = saturate(-dot(ray.Direction,normal));
        float4 optics = PaneOptics(address,rigid);
        float cosInside = sqrt(max(0.01,1.0 - (1.0-cosine*cosine)/(optics.y*optics.y)));
        float r = (optics.y-1.0)/(optics.y+1.0);
        float fresnel = optics.y == 1.0 ? 0.0 : lerp(r*r,1.0,pow(1.0-cosine,5.0));
        // A pigmented sheet reflects at the front interface even over
        // clear parts of the print. Split the remaining energy between
        // diffuse pigment and the clear two-interface path.
        bool pigmented = optics.w > 0.0;
        float sheetReflection = 2.0*fresnel/(1.0+fresnel);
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

float3 TracePanes(RayDesc ray, float limit, uint mask, bool captureVehicle, out VehiclePane pane, bool captureAll = false)
{
    float3 unused;
    return TracePaneLayers(ray,limit,mask,captureVehicle,pane,captureAll,0.0,unused);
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
    float3 through = TracePaneLayers(ray,reach,mask,false,pane,false,separate ? source : 0.0,sourceTint,true);
    surfaceLight = PaneDiffuseLight(pane.diffuse,pane.t,source,transmission);
    if (!separate) sourceTint = through;
    return through;
}

// Estimate the change in beam area across a curved windshield. Flat
// panes have constant lateral displacement and exactly unit gain.
float3 SunThroughGlass(RayDesc ray)
{
    bool focus = !(qualityFlags & DisableGlassFocus) && budgetPressure < 0.35;
    VehiclePane center;
    float3 transmission = TracePanes(ray,ray.TMax,ThinPaneMask,focus,center);
    if (center.t <= 0.04 || center.t > 3.0 || center.weight < 0.003) return transmission;
    float3 d = ray.Direction;
    float3 u = normalize(cross(abs(d.z)<0.95 ? float3(0,0,1) : float3(0,1,0),d));
    float3 v = cross(d,u);
    float2 optics = PaneOptics(center.instanceId*MetaStride,true).xy;
    float3 shift = GlassExitOffset(d,center.normal,optics);
    float3 basis[2] = {u,v};
    float3 dx = u, dy = v;
    [loop] for (uint j=0u; j<2u; ++j)
    {
        RayDesc side = ray;
        side.Origin += 0.045*basis[j];
        side.TMax = min(ray.TMax,center.t+0.12);
        VehiclePane other;
        TracePanes(side,side.TMax,ThinPaneMask,true,other);
        if (!other.t || other.instanceId != center.instanceId || abs(other.t-center.t)>0.12 ||
            dot(center.normal,other.normal)<0.85) return transmission;
        float3 change = (GlassExitOffset(d,other.normal,optics)-shift)/0.045;
        if (j == 0u) dx += change;
        else dy += change;
    }
    float area = dot(cross(dx,dy),d);
    return transmission * lerp(1.0,rcp(clamp(area,0.87,1.15)),saturate(center.weight*12.0));
}
