// Separate the common reprojection from consumer-specific tolerances.
// A fixed-rate checker only pays for this when considering the environment.
struct ReflectionHistoryTap
{
    float2 pixel;
    float depth;
    float4 geometry;
};

ReflectionHistoryTap ProjectReflectionReceiver(float3 relativePos)
{
    ReflectionHistoryTap tap = (ReflectionHistoryTap)0;
    if (!(flags & FlagHistoryValid)) return tap;
    float4 prev = mul(relativeWorldToPreviousClip, float4(relativePos,1.0));
    if (!(prev.w > 0.01)) return tap;
    tap.pixel = PreviousRaster(prev);
    if (InsidePreviousRaster(tap.pixel))
    {
        tap.depth = prev.w;
        int2 p = int2(tap.pixel);
        tap.geometry = previousReflectionGeometry[p];
    }
    return tap;
}

// Only borrow a probe sample after an independent world ray established the
// receiver and the remote depth. A five-frame refresh cycle cannot lock
// to the checkerboard, 2x2 or 4x4 sample rotation.
bool TryEnvironment(uint2 pixel, float3 relativePos, float3 normal, float rough, RayDesc ray,
    ReflectionHistoryTap history, uint tileRate, bool vehicle,
    out float remote, out float3 color, out bool checkForeground)
{
    remote = -1.0;
    color = 0.0;
    checkForeground = false;
    if (!(passOptions.w & HasEnvironmentHistory) ||
        ray.Direction.z < 0.28 || dot(relativePos, relativePos) > 40.0 * 40.0 ||
        (Hash(pixel.x + pixel.y * renderSize.x) + frame) % 5u == 0u) return false;
    if (!vehicle && rough < WorldEnvironmentRoughnessMin) return false;
    if (vehicle) CountEvent(33);
    bool adaptive = (flags & FlagAdaptive) || budgetPressure > 0.0;
    if ((flags & FlagTiles) && adaptive && (tileRate & 127u) < 3u) return false;
    if (!adaptive) history = ProjectReflectionReceiver(relativePos);
    if (!history.depth) return false;
    const float2 motion = HistoryMotion(history.pixel,pixel);
    if (dot(motion,motion) > 4.0) return false;
    // A stationary camera does not imply stationary paint.
    [branch] if (vehicle)
    {
        if (!FollowsCamera(pixel,motion)) return false;
    }
    const int2 tap = int2(history.pixel);
    const float4 old = history.geometry;
    if (!all(isfinite(old)) || old.z <= 0.0 || abs(old.z - history.depth) > max(0.05, 0.01 * history.depth) ||
        dot(UnpackOctNormal(old.xy), normal) < (vehicle ? 0.9995 : 0.995)) return false;

    const bool sky = old.w == -1.0;
    // A sharp coat magnifies small errors in a low-resolution facade.
    // Sky reuse only validates a miss and keeps the native sky unchanged.
    if (vehicle && !sky && rough < 0.10) return false;
    if (sky ? (ray.Direction.z < 0.45 || ray.TMax < 70.0) : (old.w < 35.0 || old.w >= ray.TMax)) return false;
    // Project the previous world hit from the map's own centre. The difference
    // from the uncorrected direction bounds the parallax error at occlusion edges.
    const float3 offset = ray.Origin - environmentOrigin.xyz;
    const float3 dir = sky ? ray.Direction : normalize(offset + ray.Direction * old.w);
    if (dir.z < 0.18 || dot(dir, ray.Direction) < 0.985) return false;
    float2 uv;
    float4 depths;
    if (!EnvironmentDepths(dir,uv,depths)) return false;
    [branch] if (sky)
    {
        if (!all(depths == -1.0)) return false;
    }
    else
    {
        const float4 sampleValue = environmentMap.SampleLevel(linearClamp,uv,0.0);
        if (!all(isfinite(sampleValue)) || sampleValue.w < 30.0 ||
            any(abs(depths - sampleValue.w) > 0.04 * sampleValue.w)) return false;
        const float3 hit = dir * sampleValue.w - offset;
        remote = dot(hit, ray.Direction);
        const float3 error = hit - ray.Direction * remote;
        if (remote >= ray.TMax || abs(remote - old.w) > old.w * 0.035 || dot(error,error) > (vehicle ? 0.04 : 0.16)) return false;
        const float4 last = previousReflectionColor[tap];
        const float peak = RadiancePeak(last.rgb);
        // Keep the native HDR colour only where it agrees with the traced
        // lighting. Never bake a second fog or specular response into it.
        if (!all(isfinite(last)) || last.a < 0.96 || RadiancePeak(abs(sampleValue.rgb - last.rgb)) > (vehicle ? 0.012 + 0.15 * peak : 0.025 + 0.28 * peak)) return false;
        // Ease small exposure differences without shifting the hue. Leave
        // black texels black and let the next full ray reset the reference.
        const float gain = clamp((peak + 0.02) / (RadiancePeak(sampleValue.rgb) + 0.02), 0.85, 1.15);
        color = max(0.0, sampleValue.rgb) * lerp(1.0, gain, 0.5);
    }
    // Always trace the foreground on a vehicle, even if its own mesh
    // fell out of the traffic grid. Keep the full segment for emission.
    if (vehicle)
    {
        checkForeground = true;
        if (sky) CountEvent(34);
        else CountEvent(35);
        return true;
    }
    // A nearby dynamic obstruction still needs a real visibility and material
    // query. The height grid is relative to the current eye, not the probe.
    [unroll]
    for (uint j = 0; j < 5; ++j)
    {
        const float3 pointOnRay = ray.Origin + (float(j) * 3.0) * ray.Direction;
        const int2 cell = int2(floor((pointOnRay.xy - EyePosition().xy) * 0.25 + 16.0));
        int2 bounded = clamp(cell,0,31);
        checkForeground = checkForeground || any(cell != bounded);
        const float top = trafficHeights[bounded.y * 8 + bounded.x / 4][bounded.x & 3];
        checkForeground = checkForeground || top >= pointOnRay.z - 1.5;
    }
    return true;
}

// Receiver roughness is in [0.04, 0.95]. Negative values denote motion.
// Reserve the next negative interval for emission without rigid motion so
// reconstructed samples carry the same history rejection as their sources.
float PackGuideRoughness(float rough, bool moving, bool animated)
{
    return animated ? -1.0 - rough : moving ? -rough : rough;
}

float GuideRoughness(float w)
{
    return frac(abs(w));
}

// One specular bounce at a nearby windscreen or side window. Stop at
// opaque geometry or sky, without recursively reflecting more panes.
float3 VehiclePaneRadiance(RayDesc incident, VehiclePane pane, float3 eye)
{
    RayDesc bounce;
    float3 pos = incident.Origin + pane.t * incident.Direction;
    float bias = OriginBias(pos,pane.t);
    bounce.Origin = pos + bias*pane.normal;
    bounce.Direction = reflect(incident.Direction, pane.normal);
    bounce.TMin = 0.5*bias;
    bounce.TMax = min(incident.TMax, 40.0);
    HitInfo hit;
    bool solid = TraceMaterial(bounce, RAY_FLAG_NONE, true, hit);
    float3 transmission = 1.0;
    if (!(qualityFlags & DisableLayeredGlass) && budgetPressure < 0.35)
        transmission = PaneTransmission(bounce,solid ? hit.t : bounce.TMax);
    if (!solid) return transmission*OpticalSky(bounce.Direction);
    float confidence;
    return transmission * ShadeHit(hit, bounce.Origin + hit.t * bounce.Direction, eye, -bounce.Direction,
                    0.002, false, confidence, 1.0, true);
}

#include "dxrlayers.hlsli"

// Reject uncovered tiles before reconstructing the primary ray. Media
// can still request a ray outside the projected mirror footprint.
bool MirrorTile(uint2 pixel)
{
    if (!(passOptions.w & HasMirrors)) return false;
    uint2 tile = ScreenTile(pixel,uint2(64,36),renderSize);
    return (reflectorTiles[tile.y>>1u][(tile.y&1u)*2u+(tile.x>>5u)] & (1u<<(tile.x&31u))) != 0u;
}

// Exact polygon coverage in a short segment around the visible receiver.
// The inset is excluded from all world masks, including its own bounce.
bool ProbeInset(bool mirrorTile, float3 direction, float reach, out RayDesc ray,
    out float3 contact, out float3 normal, out float3 oldCentre, out float3 oldNormal, out uint owner, out bool tracked)
{
    ray = (RayDesc)0;
    contact = normal = oldCentre = oldNormal = 0.0;
    owner = 0u;
    tracked = false;
    if (!mirrorTile) return false;
    RayDesc probe;
    probe.Origin = EyePosition();
    probe.Direction = direction;
    probe.TMin = max(nearClip,reach-0.045);
    probe.TMax = reach+0.006;
    if (!(reach > nearClip) || !isfinite(reach) || !all(isfinite(direction)) || probe.TMin >= probe.TMax) return false;
    bool hasHit = false;
    float bestT = probe.TMax;
    uint hitInstance = 0u;
    float3x4 hitObjectToWorld = (float3x4)0;
    float3x4 hitWorldToObject = (float3x4)0;
    const uint probePasses = (passOptions.w & HasDynamicScene) ? 2u : 1u;
    [loop] for (uint passIdx = 0u; passIdx < probePasses; ++passIdx)
    {
        RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
        if (passIdx == 0u) q.TraceRayInline(scene,RAY_FLAG_NONE,0x40u,probe);
        else q.TraceRayInline(dynamicScene,RAY_FLAG_NONE,0x40u,probe);
        while (q.Proceed()) {}
        if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
        {
            hasHit = true;
            bestT = q.CommittedRayT();
            probe.TMax = bestT;
            hitInstance = q.CommittedInstanceID();
            hitObjectToWorld = q.CommittedObjectToWorld3x4();
            hitWorldToObject = q.CommittedWorldToObject3x4();
        }
    }
    if (!hasHit) return false;
    normal = normalize(mul((float3x3)hitObjectToWorld,float3(0,0,1)));
    if (dot(normal,direction) >= 0.0) return false;
    contact = probe.Origin + direction*bestT;
    uint address = hitInstance*MetaStride;
    uint motionKind = CurrentInstanceMotion(passOptions.w,instanceMeta.Load(address+MetaMotionKind));
    owner = instanceMeta.Load(address+MetaHistoryOwner);
    tracked = motionKind != 0u;
    oldCentre = contact;
    oldNormal = normal;
    if (motionKind == MotionReproject)
    {
        float4 a = asfloat(instanceMeta.Load4(address+MetaPrevious));
        float4 b = asfloat(instanceMeta.Load4(address+MetaPrevious+16u));
        float4 c = asfloat(instanceMeta.Load4(address+MetaPrevious+32u));
        // The optical axis can differ from the physical plane normal.
        // Reproject the same point on the moving outline in that case.
        float2 xy = mul(hitWorldToObject,float4(contact,1.0)).xy;
        oldCentre = float3(a.w,b.w,c.w) + xy.x*float3(a.x,b.x,c.x) + xy.y*float3(a.y,b.y,c.y);
        oldNormal = normalize(float3(a.z,b.z,c.z));
    }
    else if (!tracked && !owner)
    {
        // Static placements have no transform history. Their current plane
        // is valid in both frames, even when the camera moves.
        tracked = true;
        owner = Hash(q.CommittedInstanceID()+1u);
    }
    float bias = OriginBias(contact,reach);
    ray.Origin = contact + normal*bias;
    ray.Direction = reflect(direction,normal);
    ray.TMin = 0.5*bias;
    uint optics = instanceMeta.Load(address+MetaMeshSlot);
    if ((optics >> 24u) == 0xd1u)
    {
        // Expand the field about the inset centre without changing coverage.
        float scale = clamp(float(optics & 65535u) / 1024.0,1.0,4.0);
        // Subtract the eye before adding the short ray. Subtracting two
        // world-space points quantizes the inset as the vehicle moves.
        float3 centre = mul(q.CommittedObjectToWorld3x4(),float4(0,0,0,1));
        float3 segment = direction*q.CommittedRayT();
        float3 widened = segment + (scale-1.0)*(segment-(centre-probe.Origin));
        if (scale > 1.0 && dot(widened,normal) < -1e-5)
        {
            ray.Direction = reflect(normalize(widened),normal);
            // Use the effective local normal for the virtual image history.
            float3 adjusted = normalize(ray.Direction-direction);
            oldNormal = normalize(oldNormal + (adjusted-normal));
            normal = adjusted;
        }
        ray.TMin = max(ray.TMin,float((optics>>16u)&255u)*0.001);
    }
    ray.TMax = max(1.0,maxRayDistance);
    return true;
}

#include "dxrmedia.hlsli"

// Share the extinction profile with reflected fog without sampling local
// lights or tracing shadows. Fade both hits and misses to one directional
// background, keeping the sun above the horizon and out of enclosed spaces.
float4 InsetHaze(RayDesc ray)
{
    float skyWeight = smoothstep(0.0,0.16,ray.Direction.z);
    float3 sky = OpticalSky(ray.Direction,skyWeight);
    float3 enclosed = min(sky,max(0.0,ambientColor*ambientScale));
    float opacity = 0.0;
    if (HasSegmentFog(ray.TMax))
        opacity = saturate(AirWeights(ray.Origin+0.5*ray.TMax*ray.Direction,ray.TMax).x);
    return float4(lerp(sky,enclosed,interiorFactor),opacity);
}

bool OpticalPrimary(uint2 pixel, bool mirrorTile, float3 direction, inout float reach, out float3 radiance)
{
    radiance = 0.0;
    float3 contact, normal, oldCentre, oldNormal;
    uint owner;
    bool tracked;
    RayDesc ray;
    SurfaceHit endpoint = (SurfaceHit)0;
    bool resolved = false;
    bool mirror = ProbeInset(mirrorTile,direction,reach,ray,contact,normal,oldCentre,oldNormal,owner,tracked);
    float3 through = 1.0, specular = 0.0;
    [branch] if ((passOptions.w & HasMedia) && reach > nearClip && all(isfinite(direction)) && dot(direction,direction)>0.5)
    {
        RayDesc camera;
        camera.Origin = EyePosition();
        camera.Direction = direction;
        camera.TMin = nearClip;
        camera.TMax = mirror ? min(reach,length(contact-camera.Origin)) : reach;
        float first;
        float3 transmission, fresnel;
        if (RefractMedia(camera,true,first,transmission,fresnel,endpoint,resolved))
        {
            ray = camera;
            reach = first;
            through = transmission;
            specular = fresnel;
            mirror = false;
        }
        else if (!mirror) return false;
        else
        {
            RayDesc reflectedRay = ray;
            if (RefractMedia(reflectedRay,false,first,transmission,fresnel,endpoint,resolved))
            {
                ray = reflectedRay;
                through = transmission;
                specular = fresnel;
                // A refracted path no longer has a single virtual plane.
                mirror = false;
            }
        }
    }
    else if (!mirror) return false;
    float3x4 transform = (float3x4)0;
    bool found = endpoint.t > 0.0;
    if (!resolved)
        found = IntersectMaterial(ray,RAY_FLAG_NONE,false,false,endpoint,transform);
    else if (found)
        transform = InstanceTransform(endpoint.instanceId);
    HitInfo hit = (HitInfo)0;
    if (found) found = EvaluateSurface(ray,false,endpoint,transform,hit);
    float distanceHit = found ? hit.t : ray.TMax;
    float4 haze = float4(0,0,0,-1);
    // All visible emitters on a short segment are in the clear region too.
    if (mirror && !debugView && distanceHit > InsetClearFraction*ray.TMax) haze = InsetHaze(ray);
    float source;
    uint tag;
    const uint mask = PaneMask;
    float4 emission = ReflectionEmission(ray,distanceHit,source,tag,EmitterCoverOwner(hit),mask,haze);
    float3 background = 0.0;
    [branch] if (emission.a > 0.0)
    {
        if (found)
        {
            background = RebuiltLight(hit,ray.Origin+hit.t*ray.Direction,-ray.Direction,SurfaceLightOptions(true));
            if (haze.a >= 0.0)
                background = lerp(haze.rgb,background,InsetVisibility(distanceHit,ray.TMax,haze.a,false));
        }
        // InsetHaze already sampled this direction for the distance fade.
        else if (haze.a >= 0.0) background = haze.rgb;
        else background = OpticalSky(ray.Direction);
    }
    float3 backgroundTint;
    const float3 foreground = PaneForeground(ray,distanceHit,mask,background,emission,source,tag,0.0,backgroundTint);
    radiance = background * backgroundTint + foreground;
    radiance = specular+through*radiance;
    if ((passOptions.w & HasLayerHistory) && mirror && found && tracked && !tag && source < 0.0 &&
        all(isfinite(oldNormal)))
        radiance = ResolveSpecularLayer(pixel,Hash(owner^0xa3f12u),hit,ray.Origin+hit.t*ray.Direction,
            contact,normal,oldCentre,oldNormal,radiance);
    return all(isfinite(radiance));
}

// Carry receiver classification through the tile sort. JobVehicle also
// covers bodywork beyond the 35 m range of the close paint path.
static const uint JobPaint = 1u;
static const uint JobMirror = 2u;
static const uint JobMapped = 4u;
static const uint JobForeground = 8u;
static const uint JobCoarse = 16u;
static const uint JobSurface = 32u;
static const uint JobVehicle = 64u;
static const uint JobScreen = 128u;

struct ReflectionJob
{
    uint pixel;
    float3 rayOrigin;
    float3 rayDirection;
    uint rayRange;
    SurfaceHit surfaceHit;
    uint shadingOct;
    uint2 mappedHalf;
    float viewDepth;
    uint roughRemote;
    uint options;
};

// Gather owns rejected pixels and holes. The shading lane owns the
// outputs of a live job, even when sorting moves it to another wave.
void StoreTrace(uint2 pixel, float4 value, float4 guide, float4 motion)
{
    outputReflection[pixel] = value;
    reflectionGuide[pixel] = guide;
    reflectionMotion[pixel] = motion;
}

// Keep the traced endpoint and receiver together across the lane reorder.
// Adaptive sampling runs in original screen order.
void GatherReflection(uint3 id, out ReflectionJob job)
{
    job = (ReflectionJob)0;
    if (!RemapTile(id)) return;
    if (any(id.xy >= renderSize)) return;
    const uint receiver = rasterSurfaces[SurfaceIndex(id.xy)];
    const int2 pixel = int2(id.xy);
    bool valid = false;
    float3 relativePos = 0.0;
    if (receiver & ReflectSurface) relativePos = RelativeWorldAt(pixel, valid);
    const float viewDepth = dot(worldToClip[3].xyz, relativePos);
    if (!valid || !(viewDepth > 0.01 && viewDepth <= 65000.0))
    {
        StoreTrace(id.xy,0.0,0.0,0.0);
        return;
    }

    const float3 eye = EyePosition();
    const float dist = length(relativePos);
    const float3 forward = dist > 1e-5 ? relativePos / dist : float3(0.0, 1.0, 0.0);

    const float3 normal = ReceiverNormal(receiver,FacingGBufferNormal(pixel,relativePos));
    const uint roughnessByte = ReceiverRoughnessByte(receiver);
    const float rough = float(roughnessByte) / 255.0;

    ReflectionHistoryTap history = (ReflectionHistoryTap)0;
    uint tileRate = 0u;
    const bool vehicle = (uint(materialId[pixel] * 255.0 + 0.5) & 7u) == 2u;
    const bool paint = dist < 35.0 && vehicle;
    const bool mirror = rough <= 0.055 || (paint && SupportsSharpLayer(rough));
    const bool scatter = !mirror && (flags & FlagRoughRays) && rough > 0.06;
    const bool adaptive = (flags & FlagAdaptive) != 0u;
    const bool schedule = (flags & FlagHistoryValid) && (adaptive || budgetPressure > 0.0);
    // Classify already packed the effective roughness. Only the adaptive
    // budget and the vehicle coat still need the host's raw material.
    float4 material = 0.0;
    [branch] if ((schedule && rough >= ReflectionVarianceMin) || (vehicle && scatter))
        material = gbufferSpecular[pixel];

    const bool forcedMirror = mirror && ((dist < 18.0 && budgetPressure < 0.5) ||
        (!(qualityFlags & DisablePaintGlassSky) && paint && dist < 4.0));
    const float coat = vehicle && scatter ? smoothstep(0.50, 0.60, material.g) : 0.0;
    const bool centrePhase = CoatCentrePhase(id.x,id.y,frame,(flags & FlagFastChecker) != 0u);
    bool followEmitter = false;
    int skip = IsCheckerSkipped(id.xy, rough) ? 1 : (IsRoughSkipped(id.xy, rough) ? 2 : 0);
    if (!(flags & FlagHistoryValid) || CanSkipReflectionSchedule(adaptive,vehicle,rough))
    {
        // All adaptive rays on a cut and very smooth world surfaces
        // trace both checker phases. Pressure alone keeps the fixed lattice.
        if (adaptive) skip = 0;
    }
    else if (schedule)
    {
        history = ProjectReflectionReceiver(relativePos);
        const float2 previousPixel = history.pixel;
        bool stable = false;
        float variance = 1.0;
        bool contact = false;
        const float2 motion = HistoryMotion(previousPixel,id.xy);
        const float speedSquared = dot(motion,motion);
        // Keep geometry for moving emitters, but skip colour history when
        // motion, gloss or a newly active tile already requires a fresh ray.
        bool needsVariance = rough >= ReflectionVarianceMin && speedSquared <= 8.0 * 8.0;
        if (flags & FlagTiles)
        {
            tileRate = workList[AgeAddress(id.xy >> 3u)] & 255u;
            needsVariance = needsVariance && (tileRate & 127u) >= 3u;
        }
        if (history.depth > 0.0)
        {
            const float4 old = history.geometry;
            const bool sameSurface = abs(old.z - history.depth) < max(0.08, history.depth * 0.02) && dot(normal, UnpackOctNormal(old.xy)) > 0.94;
            followEmitter = sameSurface && EmissionHistory(old.w);
            contact = !(qualityFlags & DisableCloseReflection) && sameSurface && old.w > 0.0 && old.w < 1.2 && rough < 0.42;
            stable = sameSurface && !followEmitter && needsVariance;
            [branch] if (stable)
            {
                const uint2 tap = uint2(previousPixel);
                const uint2 side = renderSize.x > 1u
                    ? uint2(ContrastNeighbour(tap.x,renderSize.x),tap.y)
                    : uint2(tap.x,ContrastNeighbour(tap.y,renderSize.y));
                const float4 a = previousReflectionColor[tap];
                const float4 b = previousReflectionColor[side];
                variance = RadiancePeak(abs(a.rgb - b.rgb)) / (0.05 + RadiancePeak(a.rgb));
                if (a.a > 0.08 && a.a < 0.9) stable = false;
            }
        }
        const float strength = max(budgetPressure, adaptive ? 0.5 : 0.0);
        const float contribution = min(material.r, material.b) * (1.0 - rough);
        const bool urgent = !stable || variance > 0.45;
        if (urgent)
        {
            if (followEmitter || adaptive) skip = 0;
        }
        else if (rough >= max(0.46 - 0.16 * strength, fullRoughness) && viewDepth > 70.0 - 45.0 * strength &&
                 contribution < 0.55 && speedSquared < 3.0 * 3.0 && variance < 0.2)
            skip = any(id.xy & 3u) ? 4 : 0;
        else if (viewDepth > 25.0 && contribution < strength * 0.45 && rough > 0.18 && !IsAnchor(id.xy))
            skip = 2;

        if (adaptive)
        {
            // Reserve anchors and disocclusions. Redistribute the remaining fine rays
            // within this wave without increasing the number chosen by the coarse policy.
            const bool eligible = !urgent && !IsAnchor(id.xy);
            const uint budget = WaveActiveCountBits(eligible && skip == 0);
            const uint candidates = WaveActiveCountBits(eligible);
            // An empty or full budget leaves the original mask unchanged.
            if (budget && budget < candidates)
            {
                const bool important = eligible && (contact || variance > 0.15 ||
                    speedSquared > 3.0 * 3.0 || contribution > 0.3);
                const uint high = WaveActiveCountBits(important);
                const uint low = candidates - high;
                const uint highRank = WavePrefixCountBits(important);
                const uint lowRank = WavePrefixCountBits(eligible && !important);
                const uint groupSize = important ? high : low;
                const uint rank = (important ? 0u : high) +
                    ((important ? highRank : lowRank) + frame) % max(groupSize,1u);
                if (eligible) skip = rank < budget ? 0 : (skip == 0 ? 2 : skip);
            }
        }
        // Leave the 4x4 lattice and a rotating refresh intact. Reject
        // changes per pixel even on tiles classified as calm last frame.
        bool refresh = ((id.x & 3u) | ((id.y & 3u) << 2u)) == (frame & 15u);
        if ((tileRate & 128u) && stable && !contact && variance < 0.075 && speedSquared < 1.25 * 1.25 &&
            viewDepth > 18.0 && rough > 0.34 && contribution < 0.28 && budgetPressure > 0.0 &&
            !refresh && any(id.xy & 3u) && skip != 4 && !vehicle)
        {
            if (!skip) CountEvent(56);
            skip = 4;
        }
        // Rotate a fine sample through the sparse lattice while retaining the fixed anchor.
        if (skip == 4 && refresh) skip = 0;
    }
    else if (NeedsFixedEmitterHistory(skip != 0,forcedMirror,coat,centrePhase))
    {
        // Preserve the centre direction on both checker phases, including
        // traced anchors. Fixed sampling has no receiver reprojection.
        const float4 old = previousReflectionGeometry[id.xy];
        followEmitter = EmissionHistory(old.w) && abs(old.z - viewDepth) < max(0.08, viewDepth * 0.02) &&
            dot(normal, UnpackOctNormal(old.xy)) > 0.94;
        if (followEmitter) skip = 0;
    }
    // Use one deterministic centre sample on nearby mirror lobes. Retain
    // the adaptive checkerboard when the frame is already over budget.
    if (forcedMirror) skip = 0;
    if (skip != 0)
    {
        // Negative w reserves this vector for Fill. Preserve the exact
        // roughness byte and the same half-float depth as traced neighbours.
        // Fill reads the guide for its own hole before replacing it. The
        // motion tag prevents other lanes from using this as a traced tap.
        float2 encoded = PreserveFillNormal(rough,qualityFlags) ? PackOctNormal(normal) : 0.0;
        StoreTrace(id.xy,0.0,float4(encoded,0,0),float4(roughnessByte,viewDepth,0,-float(skip)));
        return;
    }

    float3 shading = normal;
    [branch] if (paint && mirror)
    {
        // Match the glass replay on smooth paint. A tiny change in the
        // encoded hood normal can move a reflected pane by several pixels.
        float3 sum = normal * 2.0;
        const int taps = !(qualityFlags & DisablePaintGlassSky) && dist < 12.0 ? 8 : 4;
        [loop] for (int k = 0; k < taps; ++k)
        {
            const int2 axis = k < 2 ? int2(1,0) : k < 4 ? int2(0,1) : k < 6 ? int2(1,1) : int2(1,-1);
            const int2 tap = clamp(pixel + axis * ((k & 1) ? -1 : 1), int2(0,0), int2(renderSize) - 1);
            if (taps == 8 && (uint(materialId[tap]*255.0+0.5) & 7u) != 2u) continue;
            const float3 n = DecodeGBufferNormal(gbufferNormal[tap]);
            const float d = dot(n,normal);
            sum += n * ((k < 4 ? 1.0 : 0.5) * sign(d) * smoothstep(0.9996,0.99995,abs(d)));
        }
        shading = normalize(sum);
    }
    else if (!mirror) shading = ReflectionNormal(pixel, normal);
    float3 reflDir = reflect(forward, shading);
    if (scatter)
    {
        uint state = Hash(id.x + id.y * renderSize.x + frame * 0x9e3779b9u);
        const float angle = Random(state) * 6.2831853;
        // Match the vehicle mask in SSR.fx: category 2 is the car body.
        // Keep the base gloss for coverage and sampling density. Only the clear
        // top layer determines the reflected ray spread on glossy paint.
        const bool centre = followEmitter || centrePhase;
        const float rayRoughness = lerp(rough, centre ? 0.0 : min(rough, 0.10), coat);
        const float radius = sqrt(Random(state)) * rayRoughness * rayRoughness * 0.35;
        const float3 tangent = normalize(cross(abs(reflDir.z) < 0.95 ? float3(0,0,1) : float3(0,1,0), reflDir));
        const float3 dir = normalize(reflDir + radius * (cos(angle) * tangent + sin(angle) * cross(reflDir, tangent)));
        if (dot(dir, shading) > 0.0) reflDir = dir;
    }
    if (dot(reflDir, shading) > 0.0)
    {
        RayDesc ray;
        const float bias = (qualityFlags & DisableCloseReflection) || !paint ? 0.06 : lerp(0.022,0.06,smoothstep(2.0,12.0,dist));
        const float3 relativeOrigin = relativePos + (paint && mirror ? shading : normal) * max(bias, 0.003 * dist);
        ray.Origin = eye + relativeOrigin;
        ray.Direction = reflDir;
        ray.TMin = bias;
        const float savings = max(budgetPressure, (flags & FlagAdaptive) ? 0.45 : 0.0) *
            smoothstep(25.0, 85.0, dist) * smoothstep(0.18, 0.5, rough);
        ray.TMax = maxRayDistance * (1.0 - 0.65 * savings);
        float remote = -1.0;
        float3 mapped = 0.0;
        bool foreground = false;
        // Preserve the host SSR decision. A short full-resolution search can
        // still find small nearby objects missed at half resolution.
        bool mappedHit = false;
        // Even the longest contact march (6 m) ends inside the 8 m
        // local-light fade. A screen-only hit cannot supply that blend.
        const bool allowContact = vehicle || !MayNeedFacadeLighting(shading.z,rough);
        bool mainSearch = !(flags & FlagHasSsrMask);
        [branch] if (allowContact && (!debugView || debugView == 8u) && dist < (mainSearch ? 35.0 : 20.0) && rough < 0.35 &&
            (mainSearch || budgetPressure < 0.75))
        {
            ScreenHit screen;
            float reach = mainSearch ? lerp(6.0,3.0,budgetPressure) : 2.0;
            if (StaticScreenContact(relativeOrigin,reflDir,min(ray.TMax,reach),8u,0.1,screen))
            {
                mapped = secondaryColor[screen.pixel].rgb;
                mappedHit = all(isfinite(mapped));
                if (mappedHit)
                {
                    remote = screen.travel;
                    mapped = ScreenRadiance(mapped);
                    CountEvent(66);
                }
            }
        }
        // The pre-fog scene can already include the host's lens replay.
        // An environment lookup uses the same payload but has no replay.
        const bool fromScreen = mappedHit;
        RayDesc primary = ray;
        if (!mappedHit)
        {
            mappedHit = TryEnvironment(id.xy, relativePos, shading, rough, ray, history, tileRate, vehicle, remote, mapped, foreground);
            if (mappedHit)
            {
                CountEvent(27);
                if (foreground)
                {
                    // Keep the original segment for emissive lenses, signs and glass.
                    primary.TMax = min(primary.TMax, remote > 0.0 ? remote * 0.96 : 32.0);
                    CountEvent(30);
                }
                else if (remote > 0.0) CountEvent(29);
                else CountEvent(28);
            }
            else CountEvent(31);
        }
        job.pixel = (id.x & 0xffffu) | (id.y << 16u);
        job.rayOrigin = ray.Origin;
        job.rayDirection = ray.Direction;
        job.rayRange = f32tof16(ray.TMin) | (f32tof16(ray.TMax) << 16u);
        const float2 shadingOct = PackOctNormal(shading);
        job.shadingOct = f32tof16(shadingOct.x) | (f32tof16(shadingOct.y) << 16u);
        job.viewDepth = viewDepth;
        job.roughRemote = f32tof16(rough) | (f32tof16(remote) << 16u);
        bool coarse = savings > 0.25;
        job.options = (paint ? JobPaint : 0u) | (mirror ? JobMirror : 0u) | (mappedHit ? JobMapped : 0u) |
            (foreground ? JobForeground : 0u) | (coarse ? JobCoarse : 0u) | (vehicle ? JobVehicle : 0u) |
            (fromScreen ? JobScreen : 0u);
        job.mappedHalf = uint2(f32tof16(mapped.r) | (f32tof16(mapped.g) << 16u), f32tof16(mapped.b));
        if (!mappedHit || foreground)
        {
            CountEvent(2);
            float3x4 unused;
            SurfaceHit endpoint;
            const bool bendPanes = rough < 0.3;
            const uint traceFlags = (!bendPanes && (coarse || (rough >= 0.4 && viewDepth > 20.0)) &&
                !(passOptions.w & HasLodTransitions)) ? RAY_FLAG_FORCE_OPAQUE : RAY_FLAG_NONE;
            if (IntersectMaterial(primary,traceFlags,coarse,bendPanes,endpoint,unused)) job.options |= JobSurface;
            job.surfaceHit = endpoint;
        }
    }
    else
    {
        StoreTrace(id.xy,float4(0,0,0,viewDepth),
            float4(PackOctNormal(shading),-1.0,PackGuideRoughness(rough,false,false)),0.0);
    }
}

void FinishReflection(ReflectionJob job)
{
    uint2 id = uint2(job.pixel & 0xffffu, job.pixel >> 16u);
    float3 shading = UnpackOctNormal(float2(f16tof32(job.shadingOct), f16tof32(job.shadingOct >> 16u)));
    float viewDepth = job.viewDepth;
    float rough = f16tof32(job.roughRemote);
    float4 motion = 0.0;
    uint sharpWord = 0u;
    float hitDist = -1.0;
    bool movingHit = false;
    uint dynamicEmission = 0u;
    float3 radiance = 0.0;

    {
        float3 eye = EyePosition();
        RayDesc ray;
        ray.Origin = job.rayOrigin;
        ray.Direction = job.rayDirection;
        ray.TMin = f16tof32(job.rayRange);
        ray.TMax = f16tof32(job.rayRange >> 16u);
        float3 reflDir = ray.Direction;
        float remote = f16tof32(job.roughRemote >> 16u);
        float3 mapped = float3(f16tof32(job.mappedHalf.x), f16tof32(job.mappedHalf.x >> 16u), f16tof32(job.mappedHalf.y));
        bool mappedHit = (job.options & JobMapped) != 0u, foreground = (job.options & JobForeground) != 0u;
        bool paint = (job.options & JobPaint) != 0u, mirror = (job.options & JobMirror) != 0u;
        bool solid = (job.options & JobSurface) != 0u;
        HitInfo hit = (HitInfo)0;
        if (solid)
            solid = EvaluateSurface(ray,(job.options & JobCoarse) != 0u,job.surfaceHit,InstanceTransform(job.surfaceHit.instanceId),hit);
        float confidence = 0.0;
        if (solid)
        {
            motion = hit.motion;
            hitDist = hit.t;
            const float3 hitPos = ray.Origin + reflDir * hit.t + hit.paneOffset;
            // The road beside a sill can straddle the car shadow within one
            // 0.25 m cache cell. Keep a depth-validated screen sample, but
            // rebuild hidden road lighting locally instead of borrowing it.
            float screenCacheWeight = 1.0;
            const bool vehicle = (job.options & JobVehicle) != 0u;
            if ((hit.family & MetaPavement) && hit.t < 6.0 && vehicle)
                screenCacheWeight = smoothstep(3.0, 6.0, hit.t);
            radiance = ShadeHit(hit, hitPos, eye, -reflDir, rough * rough * 0.07 * 0.3, false, confidence,
                screenCacheWeight, true, vehicle ? 0.0 : FacadeLightingStrength(shading.z,rough));
            movingHit = hit.dynamic;
            radiance = InspectHit(hit, radiance);
        }
        else if (mappedHit && remote > 0.0)
        {
            hitDist = remote;
            radiance = mapped;
            confidence = (job.options & JobScreen) ? 1.0 : 0.0;
        }
        else
        {
            // Sky miss: leave hitDist = -1 so Filter encodes a signed sky-miss (-depth) and deferred_lighting
            // reveals the game's real REFLECTION_MAP_COLOUR (Physical Sky + Volumetric Clouds + sun/moon/stars).
            hitDist = -1.0;
            radiance = 0.0;
        }
        float emissionDistance;
        const float backgroundDistance = hitDist > 0.0 ? hitDist : ray.TMax;
        uint spriteKind;
        const float4 emission = SurfaceEmission(ray,backgroundDistance,emissionDistance,dynamicEmission,
            EmitterCoverOwner(hit),ThinPaneMask,true,float4(0,0,0,-1),spriteKind);
        if ((passOptions.w & CaptureLensReport) && dynamicEmission >= FirstControlTag && dynamicEmission < FirstBandTag)
        {
            const uint key = dynamicEmission - FirstControlTag;
            const float peak = RadiancePeak(emission.rgb);
            // Keep the brightest isolated sample and its render pixel together.
            // Quantize only the diagnostic value, in 1/8 stops from 2^-16.
            const uint level = uint(clamp(round(log2(max(peak, 1e-8)) * 8.0) + 128.0, 1.0, 255.0));
            if (peak > 0.0 && (key & 15u) < 15u && all(id.xy < 4096u))
                InterlockedMax(workList[LENS_START + (key >> 4u) * LensWords + 4u + (key & 15u)],
                    (level << 24u) | (id.y << 12u) | id.x);
        }
        // A hidden ticker or vehicle must not replace the visible source's
        // tag or suppress its static reflection motion for the upscaler.
        if (emissionDistance >= 0.0 && InvisibleSkyLayer(hitDist,emission.a,RadiancePeak(emission.rgb)))
        {
            emissionDistance = -1.0;
            dynamicEmission = 0u;
        }
        const bool showLayers = !debugView || debugView == 6u || debugView == 8u;
        const bool combineEmission = showLayers && emissionDistance >= 0.0;
        const bool openSky = combineEmission && hitDist < 0.0 && emission.a > 0.0;
        if (combineEmission && EmissionHidesSurface(emissionDistance,hitDist,emission.a))
            movingHit = false;
        else if (solid && (hit.ticker || hit.emissionChanged) && dynamicEmission != SirenTag)
            dynamicEmission = 1u;
        if (dynamicEmission)
        {
            movingHit = true;
            // w = 0 keeps this out of the rigid displacement path.
            // Preserve only measured lens radiance above the scene ceiling.
            // Overlapping channels on the same housing have an ambiguous tag.
            const bool lens = dynamicEmission == SirenTag || (dynamicEmission >= FirstControlTag && dynamicEmission < FirstLampTag) ||
                (dynamicEmission == 1u && hit.vehicleOwner != 0u);
            motion = float4(float(dynamicEmission), lens ? RadiancePeak(emission.rgb) : 0.0, 0, 0);
        }
        float3 sharp = solid && hit.ticker ? radiance : 0.0;
        float3 foregroundEmission = 0.0;
        if (combineEmission)
        {
            if (hitDist < 0.0) hitDist = emissionDistance;
            if (emission.a <= 0.001 && emissionDistance < hitDist)
            {
                hitDist = emissionDistance;
                if (!dynamicEmission) motion = 0.0;
            }
            foregroundEmission = VisibleEmission(radiance,emission,dynamicEmission,confidence);
            radiance *= emission.a;
            sharp *= emission.a;
        }
        float paneDistance = 0.0;
        bool useNativeSky = false;
        if ((hitDist > 0.0 || paint) && showLayers)
        {
            VehiclePane pane;
            float3 sourceTint;
            // The history depth follows the foreground on a sky miss. Glass
            // beyond a translucent source must still filter the visible sky.
            float reach = hitDist > 0.0 ? hitDist : min(ray.TMax,PaneBounceLimit);
            if (emissionDistance > 0.0 && emission.a > 0.001) reach = backgroundDistance;
            bool separate = emissionDistance > 0.0 && emissionDistance < reach;
            const float motionThreshold = dynamicEmission ? 1.0 : (hitDist < 0.0 ? PaneBounceMin : PaneMotionMin);
            float3 through = TracePaneLayers(ray,reach,
                ThinPaneMask,paint,pane,separate ? emissionDistance : 0.0,sourceTint,true,motionThreshold);
            if (debugView == 8u && pane.t > 0.0 && (pane.weight > PaneBounceMin || any(through < 0.999)))
                paneDistance = pane.t;
            // On a miss there was no screen replay to subtract. Delay the
            // sky lookup until the pane query distinguishes unattenuated
            // glow from smoke, tinted transmission and secondary bounces.
            [branch] if (openSky)
            {
                useNativeSky = CanOverlaySky(passOptions.w,openSky,emission.a,pane.t > 0.0 || any(through < 1.0));
                if (!useNativeSky)
                {
                    float3 sky;
                    radiance = (EnvironmentSky(ray.Direction,sky) ? sky : SkyRadiance(ray.Direction)) * emission.a;
                }
            }
            foregroundEmission *= separate ? sourceTint : through;
            foregroundEmission += PaneDiffuseLight(pane.diffuse,pane.t,emissionDistance,emission.a);
            sharp = sharp*through + max(0.0,foregroundEmission);
            if (pane.t > 0.0 && pane.t < PaneBounceLimit && pane.weight > PaneBounceMin)
            {
                if (hitDist < 0.0) radiance = OpticalSky(ray.Direction);
                float visibility = emissionDistance > 0.0 && emissionDistance < pane.t ? emission.a : 1.0;
                const float weight = visibility * pane.weight * (1.0 - smoothstep(3.0, PaneBounceLimit, pane.t));
                // Keep the transmitted sky and its depth guide even where
                // the distance fade makes a second trace negligible.
                radiance *= through;
                [branch] if (weight > PaneBounceMin)
                {
                    float3 reflected = VehiclePaneRadiance(ray, pane, eye) * weight;
                    foregroundEmission += reflected;
                    sharp += reflected;
                }
                if (hitDist < 0.0 || weight > PaneMotionMin)
                {
                    if (!dynamicEmission) motion = pane.motion;
                    hitDist = pane.t;
                }
                movingHit = true;
            }
            else radiance *= through;
        }
        const float4 air = ReflectedLayerAir(ray,hitDist,emission.a,openSky);
        // Keep extinction on the foreground even for additive glows.
        // On open sky the transmitted background already includes air.
        radiance = ReflectionThroughAir(radiance,foregroundEmission,air.a,air.rgb,openSky);
        sharp *= air.a;
        // Keep the real segment length through fog, then pass the
        // additive radiance directly to the host without an opaque hit.
        if (useNativeSky) hitDist = SkyGlow;
        // Keep the deterministic lobe separate from stochastic lighting.
        // Reconstruct checker holes per layer, then filter only the residual.
        if (passOptions.x && mirror && hitDist > 0.0 && !debugView && any(sharp > 0.0))
        {
            float3 encoded;
            sharpWord = PackCacheHdr10(min(sharp, max(radiance,0.0)),encoded);
            radiance = max(0.0, radiance - UnpackCacheHdr(encoded));
        }
        // Pass lens radiance or a source tag through the motion UAV. History
        // stays in scene units so the same colour/depth tests run in view 6.
        // The diagnostic follows the normal ray, including short screen
        // hits and transparent layers. Use the existing motion scratch
        // so history filtering cannot blend the class colours together.
        [branch] if (debugView == 8u)
        {
            float3 layer;
            if (paneDistance > 0.0 && (!combineEmission || paneDistance < emissionDistance))
                layer = float3(0,1,1);
            else if (combineEmission)
                layer = spriteKind == 2u ? float3(1,0,1) : spriteKind == 1u ? float3(1,1,1) : float3(1,0.5,0);
            else if (solid)
                layer = hit.foliage ? float3(0,1,0) : hit.vehicleOwner ? float3(1,0,0) :
                    hit.dynamic ? float3(1,1,0) : float3(0.35,0.35,0.35);
            else if (job.options & JobScreen)
                layer = float3(0.5,0.2,1);
            else if (mappedHit && remote > 0.0)
                layer = float3(0.1,0.55,0.2);
            else layer = float3(0.05,0.08,0.25);
            motion = float4(layer,0);
        }
        else if (debugView == 7u)
            motion = float4(emission.rgb, 0);
        else if (debugView == 6u)
            motion = float4(dynamicEmission ? 1 : 0, 0,
                !mappedHit || solid ? 1 : foreground ? 2 : remote > 0.0 ? 3 : 4, 0);
    }

    // Fill and Filter read the sharp layer only for smooth positive hits.
    if (passOptions.x && hitDist > 0.0 && SupportsSharpLayer(rough))
        mirrorLayer[id] = sharpWord;
    StoreTrace(id,float4(radiance,viewDepth),
        float4(PackOctNormal(shading),hitDist,PackGuideRoughness(rough,movingHit,dynamicEmission != 0u || hitDist == SkyGlow)),motion);
}

[numthreads(8,8,1)]
void Trace(uint3 id : SV_DispatchThreadID)
{
    RecordWave(id,ReflectionWave);
    ReflectionJob job;
    GatherReflection(id,job);
    if (job.viewDepth > 0.0) FinishReflection(job);
}

// A tile-local GPU work list. No full-screen payload, readback or overflow.
// The four queues group textured static meshes, vehicles, other dynamic
// materials and misses. All lanes reach every barrier, including partial tiles.
groupshared ReflectionJob reflectionJobs[64];
groupshared uint materialCounts, materialOrder[64];

// Both 8x8 shading passes use this queue independently. The caller
// clears materialCounts and synchronizes before entering the function.
uint MaterialRank(uint bin, bool active, out uint count)
{
    // At most 64 lanes contribute, so byte counters never carry. One
    // reservation per wave works on both wave32 and wave64.
    uint vote = active ? (1u << (bin * 8u)) : 0u;
    uint votes = WaveActiveSum(vote);
    uint base = 0u;
    if (votes && WaveIsFirstLane()) InterlockedAdd(materialCounts,votes,base);
    uint rank = ((WaveReadLaneFirst(base) + WavePrefixSum(vote)) >> (bin*8u)) & 255u;
    GroupMemoryBarrierWithGroupSync();
    const DiffuseQueueRange queue = DiffuseOctantRange(materialCounts,0u,bin);
    count = queue.count;
    return queue.offset + rank;
}

[numthreads(8,8,1)]
void TraceSorted(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex)
{
    RecordWave(id,ReflectionWave);
    if (!lane) materialCounts = 0u;
    GroupMemoryBarrierWithGroupSync();
    ReflectionJob job;
    GatherReflection(id,job);
    bool active = job.viewDepth > 0.0;
    uint bin = 3u, rank = 0u;
    if (job.options & JobSurface)
    {
        uint family = instanceMeta.Load(job.surfaceHit.instanceId*MetaStride+MetaAlbedoAndFlags) >> 24u;
        bin = (family & 4u) ? 1u : (family & (8u|32u)) ? 2u : 0u;
    }
    // Park the payload before the prefix sum. Only the lane index moves.
    if (active) reflectionJobs[lane] = job;
    uint count;
    rank = MaterialRank(bin,active,count);
    if (active) materialOrder[rank] = lane;
    // Only the shared order and job payload cross lanes. UAV writes to
    // inactive pixels are disjoint from every FinishReflection destination.
    GroupMemoryBarrierWithGroupSync();
    if (lane < count)
        FinishReflection(reflectionJobs[materialOrder[lane]]);
}
