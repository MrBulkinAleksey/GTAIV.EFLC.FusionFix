// One word per pixel or lighting cell. The host owns the depth and final specular
// weight. The scene supplies an independent normal and confirms coverage.
// Bits 0..21 are an octahedral normal, 22..29 roughness, 30..31 consumers.
RWStructuredBuffer<uint> rasterSurfaces : register(u36);
RWStructuredBuffer<uint> receiverMaterials : register(u38);
static const uint FlagReflections = 1u << 24;

uint ReceiverIndex(uint2 cell)
{
    return cell.x + cell.y * ((renderSize.x + 1u) >> 1u);
}

uint VisibilityIndex(uint2 cell, uint phase)
{
    return VisibilityOffset(ReceiverCells(renderSize.x,renderSize.y),phase) + ReceiverIndex(cell);
}

void StoreReceiverOcclusion(uint2 cell, float4 value)
{
    if (!(passOptions.w & HasReceiverMaterials)) return;
    uint4 bytes = uint4(round(saturate(value)*255.0));
    receiverMaterials[VisibilityIndex(cell,parity)] =
        bytes.x | (bytes.y << 8u) | (bytes.z << 16u) | (bytes.w << 24u);
}

uint ReceiverRgb565(float3 colour)
{
    uint3 rgb = uint3(round(saturate(colour)*float3(31,63,31)));
    return rgb.r | (rgb.g << 5u) | (rgb.b << 11u);
}

float ReceiverTextureLod(float distanceToEye)
{
    return clamp(log2(max(distanceToEye,1.0)*0.125),0.0,5.0);
}

// Only a solid surface with an emissive layer can reach the camera
// query. Keep separate forward layers and banded emitters on their
// existing paths. Emission here reserves HDR energy, never adds it.
float3 ReceiverEmission(SurfaceHit hit, uint address, uint3 meta)
{
    if (!(flags & FlagHasEmissive) || !meta.y || (meta.x & (64u << 24u))) return 0.0;
    uint4 offsets = instanceMeta.Load4(address + MetaUvOffset);
    uint family = instanceMeta.Load(address + MetaExtraFlags);
    float strength = asfloat(meta.z);
    float3 weights = float3(1.0-hit.bary.x-hit.bary.y,hit.bary);
    bool controlled = (family & 8192u) != 0u;
    uint base = 0u;
    if (controlled)
    {
        uint table = family >> 24u;
        if (!table || table > 64u) return 0.0;
        base = (table-1u)*4u;
        if (strength < 0.0) strength = dimmers[base + 3u].w;
        if (!(strength > 0.0)) return 0.0;
    }
    uint3 colours = EmitterColours(offsets.y,hit.primitiveId);
    float4 vertex = 1.0;
    if (controlled)
    {
        uint channel;
        vertex.rgb = ControlledTriangle(colours,weights,base,channel);
        // Here only radiance is needed. A dark lens still covers other
        // layers in GatherEmission, where its alpha must be sampled.
        if (!any(vertex.rgb > 0.0)) return 0.0;
    }
    else vertex = EmitterVertexColour(colours,weights);

    float2 uv = SurfaceUV(offsets.x,hit.primitiveId,weights);
    if (!controlled)
    {
        bool animated;
        float uvArea;
        uv = EmissionUV(offsets.w,uv,strength,animated,uvArea);
    }
    if (meta.x & (128u << 24u)) strength *= nightEmission;
    if (!(strength > 0.0) || !isfinite(strength)) return 0.0;
    float4 texel = SampleTextureRGBALod(meta.y,uv,controlled ? 0.0 : ReceiverTextureLod(hit.t));
    float alpha = EmitterAlpha(controlled,offsets.w,texel.a,vertex.a);
    return texel.rgb * vertex.rgb * (strength*alpha);
}

uint PackReceiverFinish(uint fallback, float rough, float metal, float spec)
{
    uint3 finish = uint3(round(saturate(float3(rough,metal,spec))*float3(31,31,63)));
    return ReceiverFinish(fallback,finish.x,finish.y,finish.z);
}

// Ordinary receivers retain the host's full-resolution diffuse when
// available. Emissive solids use the whole material word for the HDR estimate.
uint2 CaptureReceiverMaterial(SurfaceHit hit, uint address, uint3 meta, uint surface, out bool shareable)
{
    shareable = false;
    bool emissive = (meta.x & (32u << 24u)) != 0u;
    uint identity = ReceiverIdentity(hit.instanceId,meta.y,emissive);
    [branch] if (emissive)
    {
        float3 emitted = ReceiverEmission(hit,address,meta);
        return uint2(identity,PackCacheHdr10(emitted));
    }
    bool pbr = (surface & 16384u) != 0u;
    const bool hasDiffuse = (flags & FlagHasDiffuse) != 0u;
    float rough = 0.45, metal = 0.0, spec = 0.04, wetLimit = 0.14;
    // The host supplies the colour. With no PBR codes the entire
    // finish is constant, independent of UVs and the diffuse slot.
    [branch] if (hasDiffuse && !pbr)
    {
        shareable = true;
        return uint2(identity,PackReceiverFinish(0u,rough,metal,spec));
    }
    uint map = 0u;
    if (HasPbrMaps(surface) && meta.y && PbrMapAffectsFinish(meta.z))
        map = instanceMeta.Load(address + MetaMaterialSlots) >> 16u;
    float2 roughMetal = 1.0;
    float3 base = UnpackRgba8(meta.x).rgb;
    shareable = ShareReceiverMaterial(identity,hasDiffuse,map);
    [branch] if (!shareable)
    {
        float lod = ReceiverTextureLod(hit.t);
        uint offset = instanceMeta.Load(address + MetaUvOffset);
        float2 uv = SurfaceUV(offset,hit.primitiveId,float3(1.0-hit.bary.x-hit.bary.y,hit.bary));
        if (!hasDiffuse && meta.y)
        {
            base = SampleTextureRGBALod(meta.y,uv,lod).rgb;
            if (surface & 64u) base *= UnpackRgba8(instanceMeta.Load(address + MetaTint)).rgb;
            base = clamp(base,0.02,0.92);
        }
        if (map) roughMetal = SampleTextureRGBALod(map,uv,lod).gb;
    }
    if (pbr) ApplyPbrCodes(meta.z,(meta.z >> 24u) & 7u,roughMetal,rough,metal,spec,wetLimit);
    uint fallback = 0u;
    [branch] if (!hasDiffuse) fallback = ReceiverRgb565(base);
    return uint2(identity,PackReceiverFinish(fallback,rough,metal,spec));
}

float3 ReceiverBase(uint finish)
{
    return float3(finish & 31u,(finish >> 5u) & 63u,(finish >> 11u) & 31u) / float3(31,63,31);
}

float ReceiverDiffuse(uint finish)
{
    return ReceiverDiffuseWeight(float((finish >> 16u) & 31u)/31.0,
        float((finish >> 21u) & 31u)/31.0,float(finish >> 26u)/63.0);
}

uint2 LightingPixel(uint2 cell)
{
    return uint2(LightingSampleAxis(cell.x,renderSize.x,frame),
                 LightingSampleAxis(cell.y,renderSize.y,frame >> 1u));
}

float LightingFade(float distanceToEye)
{
    return 1.0 - smoothstep(LightingFadeStart(budgetPressure),LightingRange(budgetPressure),distanceToEye);
}

uint SurfaceIndex(uint2 p)
{
    return SurfaceWord(p.x,p.y,renderSize.x,(flags & FlagReflections) != 0u);
}

float3 ReceiverNormal(uint packed, float3 host)
{
    float2 oct = float2(packed & 2047u, (packed >> 11u) & 2047u);
    float3 sceneNormal = UnpackOctNormal(oct * (2.0/2047.0) - 1.0);
    // Preserve the host normal map. Pull extreme perturbations back towards
    // the actual triangle to avoid launching shadow rays below the surface.
    float alignment = dot(host, sceneNormal);
    return normalize(host + sceneNormal * max(0.0, 0.85 - alignment));
}

uint ReceiverRoughnessByte(uint packed)
{
    return (packed >> 22u) & 255u;
}

uint SelectReceiver(uint2 p, bool sharedMask, bool lighting, out float3 relative, out float3 host, out float distanceToEye)
{
    relative = host = 0.0;
    distanceToEye = 0.0;
    float4 spec = 0.0;
    float bound = 0.0;
    bool candidate = false;
    if (flags & FlagReflections)
    {
        spec = gbufferSpecular[p];
        bound = FinishGlossBound(spec.g,spec.r,verticalFinish.x,verticalFinish.y,verticalFinish.z,verticalFinish.w);
        candidate = MayReflect(spec.r,spec.b,bound,glossCutoff,wetness);
    }
    if (!lighting && !candidate)
    {
        CountEvent(76);
        return 0u;
    }
    // Potential polished facades still need depth, orientation and material
    // before SSR can claim the pixel. Defer only those mask tests.
    bool earlySsr = !lighting && sharedMask && !(flags & FlagProfile) && !MayNeedFacadeRay(spec.g,bound);
    [branch] if (earlySsr)
    {
        if (SharedSsrSkip(p)) return 0u;
    }
    if (waterFlags && waterGuide[p].z > 0.0) return 0u;
    bool valid;
    relative = RelativeWorldAt(int2(p),valid);
    float d2 = dot(relative, relative);
    if (!valid || !(d2 > 0.0001 && d2 < 10000.0)) return 0u;
    distanceToEye = sqrt(d2);
    const uint possible = ReceiverMask(distanceToEye,budgetPressure,candidate,lighting);
    if (!possible) return 0u;
    host = FacingGBufferNormal(int2(p),relative);

    uint consumers = 0u;
    float rough = 0.0;
    if (possible & ReflectSurface)
    {
        bool reflective;
        float gloss = spec.g;
        [branch] if (bound > gloss)
        {
            if (VerticalFinishApplies(host.z,materialId[p])) gloss = bound;
        }
        rough = ReceiverRoughness(gloss,host,reflective);
        if (reflective)
        {
            CountEvent(9);
            bool covered = false;
            if (!earlySsr && !NeedsFacadeRay(spec.g,gloss,distanceToEye))
            {
                if (sharedMask) covered = SharedSsrSkip(p);
                else covered = IsSsrSkipped(p);
            }
            if (covered) CountEvent(1);
            else consumers |= ReflectSurface;
        }
    }
    if (possible & LightSurface)
    {
        bool sun = (flags & FlagSunShadows) && sunIntensity > 0.0 && dot(host,sunDirection) > 0.0;
        if (sun || HasIndirectReceivers(flags,areaCount)) consumers |= LightSurface;
        else if ((flags & FlagLocalShadows) && (passOptions.w & LocalShadowPass))
        {
            // No other consumer needs this camera ray. Flash correction
            // has its own full-resolution mask in ResolveLighting.
            if (HasPrimaryLamp(LocateLights(EyePosition()+relative))) consumers |= LightSurface;
        }
    }
    return ReceiverRequest(consumers,uint(round(rough*255.0)));
}

uint ConfirmReceiver(uint request, float3 relative, float3 host, float distanceToEye,
    bool witness, bool capture, out bool planar, out uint2 material)
{
    planar = false;
    material = 0u;

    // The host has already resolved visibility. Only query its depth interval
    // in the existing TLAS. Reuse the same alpha and vertex-normal streams
    // as reflections without evaluating the full BSDF.
    CountEvent(64);
    float radius = ReceiverTolerance(distanceToEye);
    RayDesc ray;
    ray.Origin = EyePosition();
    ray.Direction = relative / distanceToEye;
    ray.TMin = max(0.001, distanceToEye - radius);
    ray.TMax = distanceToEye + radius;
    SurfaceHit surface;
    float3x4 transform;
    const uint queryFlags = (request == LightSurface && distanceToEye > 12.0 &&
        !(passOptions.w & HasLodTransitions)) ? RAY_FLAG_FORCE_OPAQUE : RAY_FLAG_NONE;
    if (!IntersectMaterial(ray,queryFlags,false,false,surface,transform,CameraMask)) return 0u;
    uint address = surface.instanceId * MetaStride;
    // The triangle base and material header occupy four consecutive words.
    // Keep the scalar path for queries that only need the normal.
    uint4 header = 0u;
    [branch] if (capture) header = instanceMeta.Load4(address);
    else header.x = instanceMeta.Load(address + MetaTriangleOffset);
    float3 face = TriangleNormal(header.x + surface.primitiveId,transform,ray.Direction);
    uint dedicated = instanceMeta.Load(address + MetaNormalOffset);
    uint surfaceFlags = 0u;
    [branch] if (!dedicated || capture) surfaceFlags = instanceMeta.Load(address + MetaSurface);
    uint offset = CornerNormalOffset(address,dedicated,HasPbrMaps(surfaceFlags));
    float3 n = ShadingNormal(offset,surface.primitiveId,surface.bary,transform,ray.Direction,face,0.0);
    if (!(dot(n,host) > 0.45)) return 0u;
    CountEvent(65);
    uint2 oct = uint2(round(saturate(PackOctNormal(n)*0.5+0.5)*2047.0));
    const float witnessSep = distanceToEye > 12.0 ? 0.012 + (distanceToEye - 12.0) * 0.0015 : 0.012;
    if (witness && dot(face,n) > 0.995 && dot(face,host) > 0.94 && abs(surface.t-distanceToEye) < witnessSep)
        planar = (instanceMeta.Load(address + MetaBlockerInfo) & 1u) != 0u;
    [branch] if (capture)
    {
        bool shareable;
        material = CaptureReceiverMaterial(surface,address,header.yzw,surfaceFlags,shareable);
        planar = planar && shareable;
    }
    return request | (oct.y << 11u) | oct.x;
}

// One rotating lighting owner in each 4x4 patch can confirm nearby
// lighting-only pixels. Reflections, dynamic geometry and edges always
// retain their own query. All lanes participate, including partial tiles.
groupshared float3 patchPosition[16];
groupshared uint patchNormal[16], patchMaterial[16];
groupshared uint2 patchFinish[16];

uint PatchReceiver(uint2 p, uint patchIndex, float3 relative, float3 host, float distanceToEye)
{
    uint witness = patchNormal[patchIndex];
    [branch] if (!witness) return 0u;
    if (!(receiverReactive[p] < 0.02)) return 0u;
    uint material = uint(materialId[p]*255.0+0.5);
    if (material != patchMaterial[patchIndex] || (material & 7u) == 2u) return 0u;
    float3 delta = relative - patchPosition[patchIndex];
    float3 planeNormal = UnpackOctNormal(float2(witness & 2047u,(witness >> 11u) & 2047u)*(2.0/2047.0)-1.0);
    if (!SameReceiverPlaneAt(dot(planeNormal,host),abs(dot(planeNormal,delta)),dot(delta,delta),distanceToEye)) return 0u;
    CountEvent(68);
    return LightSurface | (witness & 0x3fffffu);
}

uint ResolveVisibility(uint2 p, uint2 nominal, bool inside, bool sharedMask, bool owner, bool anchor, out uint2 material)
{
    float3 relative = 0.0, host = 0.0;
    float distanceToEye = 0.0;
    uint request = 0u;
    // Classify assigns owners only when the host scheduled surface shading.
    if (inside) request = SelectReceiver(p,sharedMask,owner,relative,host,distanceToEye);
    const bool share = (passOptions.w & HasSurfaceDispatch) && !debugView && (passOptions.w & HasMaterialGuide);
    const bool capture = (passOptions.w & HasReceiverMaterials) != 0u;
    // A clamped odd edge still owns the initialisation of its patch,
    // but cannot stand in for a witness outside the original viewport.
    const uint patchIndex = ClassifyPatch(nominal.x,nominal.y);
    const bool pending = share && !anchor && request == LightSurface;
    uint result = 0u;
    material = 0u;
    // Skip primary TLAS camera rays when G-buffer depth/normal suffice:
    // - lighting-only receivers beyond 8 m
    // - reflection receivers beyond 14 m or with roughness > 0.15 (non-mirror surfaces)
    // Keep exact ConfirmReceiver for close sharp mirrors (cars/glass) and close lighting.
    const bool skipLightOnly = request == LightSurface && distanceToEye > 8.0;
    const bool skipReflect = (request & ReflectSurface) != 0u &&
        (distanceToEye > 14.0 || ReceiverRoughnessByte(request) > 38u);
    const bool skipCameraRay = (skipLightOnly || skipReflect) && !debugView && (flags & FlagHasDiffuse);
    if (skipCameraRay)
    {
        uint2 oct = uint2(round(saturate(PackOctNormal(host)*0.5+0.5)*2047.0));
        result = (request & ~0x3fffffu) | (oct.y << 11u) | oct.x;
        if (capture && (request & LightSurface)) material = uint2(0u, PackReceiverFinish(0u, 0.45, 0.0, 0.04));
        request = 0u;
    }

    // One traversal and material decoder for both phases. Every lane runs
    // the same iteration count. Only rejected borrowers trace in phase two.
    [loop] for (uint phase = 0u; phase < (share ? 2u : 1u); ++phase)
    {
        bool trace = request != 0u && !pending;
        if (phase == 1u)
        {
            GroupMemoryBarrierWithGroupSync();
            if (pending && request != 0u)
            {
                result = PatchReceiver(p,patchIndex,relative,host,distanceToEye);
                if (capture && result) material = patchFinish[patchIndex];
            }
            trace = pending && request != 0u && !result;
        }
        bool planar = false;
        [branch] if (trace)
        {
            result = ConfirmReceiver(request,relative,host,distanceToEye,
                share && anchor && all(nominal == p) && (request & LightSurface),
                capture && (request & LightSurface),planar,material);
        }
        if (share && !phase && anchor)
        {
            patchNormal[patchIndex] = 0u;
            // Only a geometrically valid, UV-independent witness can
            // replace the remaining camera queries in this patch.
            [branch] if (planar)
            {
                if (receiverReactive[p] < 0.02)
                {
                    patchPosition[patchIndex] = relative;
                    patchMaterial[patchIndex] = uint(materialId[p]*255.0+0.5);
                    if (capture) patchFinish[patchIndex] = material;
                    patchNormal[patchIndex] = result;
                }
            }
        }
    }
    return result;
}

// Two depths on either side of one rotating slice. Keep the world-space
// reach short and fade the estimate out smoothly as pressure rises.
float ContactHorizon(uint2 pixel, float3 relative, float3 n, float distanceToEye, float contactFade, float rayLoss)
{
    if (!(passOptions.w & HasReceiverMaterials) || (flags & FlagScreenAO) || debugView)
        return 0.0;
    // The final loss is a maximum. An already stronger ray makes every
    // horizon tap redundant, including the entire faded-out region.
    const float limit = AmbientRayLoss * contactFade * (1.0-smoothstep(0.5,0.9,budgetPressure));
    [branch] if (rayLoss >= limit) return 0.0;
    float3 view = -relative / max(distanceToEye,0.001);
    float facing = dot(view,n);
    if (facing <= 0.03) return 0.0;
    const float radius = 0.32;
    float pixelSize = PixelCone() * dot(worldToClip[3].xyz,relative);
    float footprint = min(24.0,radius / max(0.001,pixelSize));
    // LightingPixel repeats every four frames. Advance the azimuth
    // between cycles as well, so each subpixel sees every orientation.
    uint phase = (flags & FlagLightingHistory) ? frame + (frame >> 2u) : 0u;
    uint slice = (Hash(ReceiverIndex(pixel >> 1u)) + phase) & 3u;
    int2 stepDir = slice == 0u ? int2(1,0) : slice == 1u ? int2(1,1) :
        slice == 2u ? int2(0,1) : int2(-1,1);
    if (slice & 1u) footprint *= 0.707107;
    if (footprint < 2.0) return 0.0;
    float2 ndc = float2(stepDir) * float2(2,-2) / float2(renderSize);
    float3 tangent = mul(clipToRelativeWorld,float4(ndc,0,0)).xyz;
    tangent -= view * dot(view,tangent);
    tangent *= rsqrt(max(1e-14,dot(tangent,tangent)));
    float side = dot(tangent,n);
    float projected = sqrt(facing*facing + side*side);
    float sinN = clamp(side/projected,-1.0,1.0);
    float2 low = float2(-sinN,sinN);
    float2 horizon = low;
    int nearStep = max(1,int(round(footprint*0.10)));
    int farStep = max(nearStep+1,int(round(footprint*0.55)));
    [loop] for (uint i = 0; i < 4u; ++i)
    {
        uint s = i & 1u;
        int2 tap = int2(pixel) + stepDir * (s ? -1 : 1) * (i < 2u ? nearStep : farStep);
        if (any(tap < 0) || any(tap >= int2(renderSize))) continue;
        if (waterFlags && waterGuide[tap].z > 0.0) continue;
        bool valid;
        float3 delta = RelativeWorldAt(tap,valid) - relative;
        if (!valid || dot(delta,n) <= 0.003) continue;
        float d2 = dot(delta,delta);
        float along = dot(delta,view);
        // A depth jump across a thin foreground silhouette should fade
        // sooner than a blocker at the same lateral distance.
        float weight = saturate((1.0 - (d2 + 1.5*along*along)/(radius*radius))*1.4);
        float sampleCos = clamp((along-0.002)*rsqrt(max(d2,1e-6)),-1.0,1.0);
        horizon[s] = max(horizon[s],lerp(low[s],sampleCos,weight));
    }
    float blocked = ContactSliceLoss(min(horizon.x,1.0),min(horizon.y,1.0),facing,side,sinN);
    return limit * saturate(blocked);
}

float ReceiverReactivity(uint2 pixel)
{
    float mask = receiverReactive[pixel];
    return isfinite(mask) ? saturate(mask) : 1.0;
}

// A null motion SRV reads as zero, which is not evidence of a static
// object. Only temporal filtering may fall back to camera reprojection.
bool ReadReceiverVelocity(uint2 pixel, out float2 velocity)
{
    velocity = receiverMotion[pixel];
    return (passOptions.w & HasReceiverMotion) && all(isfinite(velocity)) && all(abs(velocity) <= 1.0);
}

// A saturated vector rejects history even when jitter would move its
// lookup back on screen. Only a missing or invalid vector uses the camera.
float2 ReceiverRaster(uint2 pixel, float2 velocity)
{
    if (!MotionWithinViewport(velocity.x,velocity.y)) return -1.0;
    return float2(pixel) + 0.5 + velocity * float2(renderSize) + (previousJitter - jitter);
}

// Surface history follows the receiver. A tracked object can cross a
// shadow or a reflection boundary at zero screen speed. Account for
// motion relative to the world as well as motion across the screen.
struct ReceiverHistory
{
    float2 pixel;
    float depth;
    float driftSquared;
};

ReceiverHistory ProjectReceiverHistory(uint2 pixel, float2 camera, float cameraDepth, float currentDepth)
{
    ReceiverHistory history;
    history.pixel = camera;
    float2 velocity;
    if (ReadReceiverVelocity(pixel,velocity)) history.pixel = ReceiverRaster(pixel,velocity);
    const float2 drift = history.pixel - camera;
    history.depth = ReceiverHistoryDepth(cameraDepth,currentDepth,drift.x,drift.y);
    history.driftSquared = dot(drift,drift);
    return history;
}

float ReceiverHistorySpeed(uint2 pixel, float2 projected, float driftSquared)
{
    const float2 motion = HistoryMotion(projected,pixel);
    return sqrt(max(dot(motion,motion),driftSquared));
}

bool FollowsCamera(uint2 pixel, float2 cameraMotion)
{
    if (!CanVerifyReceiverMotion(passOptions.w)) return false;
    float2 velocity;
    if (!ReadReceiverVelocity(pixel,velocity) || !MotionWithinViewport(velocity.x,velocity.y)) return false;
    float2 drift = velocity * float2(renderSize) - cameraMotion;
    return dot(drift,drift) <= 0.25 && ReceiverReactivity(pixel) <= 0.1;
}

struct ScreenHit
{
    uint2 pixel;
    float travel;
    float facing;
};

// Project the depth texel itself. The march point can be half a pixel
// away from its centre, even for an exact intersection. Keep homogeneous
// coordinates to reuse the inverse depth from the crossing test.
bool StaticContactSource(uint2 pixel, float3 incident, float invDepth, float maxReactive)
{
    float4 previous = mul(relativeWorldToPreviousClip,float4(incident,invDepth));
    if (!(previous.w > 0.01 * invDepth)) return false;
    float2 camera = PreviousRaster(previous);
    if (!InsidePreviousRaster(camera)) return false;
    float2 receiver = ReceiverRaster(pixel,receiverMotion[pixel]);
    return InsidePreviousRaster(receiver) && ScreenContactMatches(camera.x,camera.y,receiver.x,receiver.y) &&
        ReceiverReactivity(pixel) < maxReactive;
}

// A screen hit needs a continuous front-to-back crossing, a small metric
// residual and a facing surface. Give ambiguous edges and misses to DXR.
bool ScreenContact(float3 start, float3 dir, float reach, out ScreenHit hit, uint steps = 8u, float maxReactive = 0.0)
{
    hit = (ScreenHit)0;
    // A ray is linear in clip space until the perspective divide. Project
    // both vectors once, including for the three possible refinement steps.
    const float4 clipStart = mul(worldToClip, float4(start,0.0));
    const float4 clipStep = mul(worldToClip, float4(dir,0.0));
    float lo = 0.0, hi = reach;
    uint refinement = 0u;
    [loop] for (uint i = 1u; i <= steps + 3u; ++i)
    {
        if (!refinement && i > steps) break;
        float t = refinement ? 0.5*(lo+hi) : reach * (float(i*i) / float(steps*steps));
        const float4 clip = clipStart + clipStep*t;
        if (clip.w <= 0.01) return false;
        float2 uv = clip.xy / clip.w * float2(0.5,-0.5) + 0.5;
        int2 q = int2(floor(uv * float2(renderSize) + jitter));
        if (any(q < 1) || any(q+1 >= int2(renderSize))) return false;
        // The inverse of the translation-free projection gives 1 / view
        // depth in W. Only a confirmed crossing needs the other three rows.
        const float z = depthTex[q];
        if (!ValidSceneDepth(z)) return false;
        const float4 tapClip = RasterClip(float2(q) + 0.5,z);
        const float invDepth = dot(clipToRelativeWorld[3],tapClip);
        if (!(invDepth > 1e-8) || !isfinite(invDepth)) return false;
        float gap = rcp(invDepth) - clip.w;
        if (gap <= 0.0)
        {
            float thickness = clamp(0.003*clip.w,0.018,0.065);
            if (lo <= 0.0 || t < 0.09) return false;
            if (-gap > thickness)
            {
                if (refinement >= 3u || -gap > 2.0*(t-lo)+thickness) return false;
                hi = t;
                ++refinement;
                continue;
            }
            if (waterFlags && waterGuide[q].z > 0.0) return false;
            // Positive W preserves the sign of the facing test.
            const float3 incident = mul(clipToRelativeWorld,tapClip).xyz;
            if (!all(isfinite(incident))) return false;
            const float3 n = FacingGBufferNormal(q,incident);
            const float facing = -dot(n,dir);
            if (!(facing > 0.15)) return false;
            // The sun blocker variant has no colour or motion dependency.
            if (maxReactive > 0.0 && !StaticContactSource(uint2(q),incident,invDepth,maxReactive)) return false;
            hit.pixel = uint2(q);
            hit.travel = t;
            hit.facing = saturate(facing);
            return true;
        }
        lo = t;
        if (refinement) ++refinement;
        if (refinement > 3u) return false;
    }
    return false;
}

// Reflected and diffuse colour require proof that the source is static.
// Sun blockers only need the depth crossing and can still use ScreenContact.
bool StaticScreenContact(float3 start, float3 dir, float reach, uint steps, float threshold, out ScreenHit hit)
{
    hit = (ScreenHit)0;
    if (!CanVerifyReceiverMotion(passOptions.w) || !(flags & FlagHistoryValid)) return false;
    return ScreenContact(start,dir,reach,hit,steps,threshold);
}
