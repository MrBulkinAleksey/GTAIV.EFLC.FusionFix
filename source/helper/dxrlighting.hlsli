// The direct passes share the same receiver and reuse decision with GI.
// Only the final pass consumes the hit tag and writes temporal history.
struct LightingReceiver
{
    uint2 pixel;
    float3 relative;
    float3 n;
    float3 relativeOrigin;
    float distanceToEye;
    float fade;
    uint tag;
};

bool LoadLightingReceiver(uint2 cell, uint tag, out LightingReceiver r)
{
    r = (LightingReceiver)0;
    if (giMode)
    {
        r.tag = tag;
        // Empty, rejected and reused cells have no prepared geometry.
        if (InactiveDiffuseHit(r.tag)) return false;
    }
    r.pixel = LightingPixel(cell);
    if (giMode && !(qualityFlags & DisablePreparedReceivers))
    {
        uint index = ReceiverIndex(cell);
        r.relative = preparedReceivers[index].relative;
        r.n = preparedReceivers[index].normal;
    }
    else
    {
        const uint packed = rasterSurfaces[SurfaceIndex(r.pixel)];
        if (!(packed & LightSurface))
        {
            r.tag = NoLightingReceiverTag;
            return false;
        }
        bool valid;
        r.relative = RelativeWorldAt(int2(r.pixel), valid);
        if (!valid) return false;
        r.n = ReceiverNormal(packed,FacingGBufferNormal(int2(r.pixel),r.relative));
    }
    r.distanceToEye = length(r.relative);
    r.fade = LightingFade(r.distanceToEye);
    r.relativeOrigin = RelativeLightingOrigin(r.relative,r.n,r.distanceToEye);
    return r.fade > 0.0;
}

uint LightingHitTag(uint2 cell)
{
    [branch] if (giMode) return giReservoirs[cell * uint2(4,2) + uint2(3,0)];
    return 0u;
}

RWStructuredBuffer<SunLighting> sunLighting : register(u39);
RWStructuredBuffer<LocalLighting> localLighting : register(u40);
RWStructuredBuffer<StorefrontEmission> storefrontEmission : register(u41);

uint ShadowSeed(uint2 pixel)
{
    return Hash(pixel.x + pixel.y * renderSize.x + frame * 0x85ebca6bu + 1u);
}

void ResetShadowKeys(uint2 slot)
{
    if (blockerCount && !reuseBlockers)
    {
        shadowBlockers[slot] = 0u;
        shadowBlockers[slot + uint2(1,0)] = 0u;
    }
}

[numthreads(8, 8, 1)]
void TraceSunShadows(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy * 2u >= renderSize)) return;
    const uint2 slot = uint2(id.x * 2u,id.y);
    ResetShadowKeys(slot);
    LightingReceiver r;
    if (!LoadLightingReceiver(id.xy,LightingHitTag(id.xy),r)) return;
    const uint2 pixel = r.pixel;
    const float3 relativePos = r.relative, n = r.n, origin = EyePosition() + r.relativeOrigin;
    const float distanceToEye = r.distanceToEye;
    SunLighting result = TransmittedSunLighting(0u,0u,0u,ShadowSeed(pixel));
    const float sunCosine = saturate(dot(n, sunDirection));
    if (sunCosine > 0.0)
    {
        const uint2 sunSlot = slot + uint2(1u,0u);
        uint high = 0u;
        if (blockerCount && reuseBlockers) high = shadowBlockers[sunSlot];
        uint sunHint = high & ShadowKeyMask;
        const float direct = RadiancePeak(sunColor) * sunIntensity * sunCosine;
        float3 direction = sunDirection;
        if (flags & FlagLightingHistory)
            direction = normalize(direction + LightDisk(direction, result.shadowState) * SunTangent());
        const float sampleCosine = saturate(dot(n, direction));
        bool building = false;
        bool blocked = ReuseBuildingShadow(pixel, relativePos, n, building);
        if (building) CountEvent(92);
        if (!blocked && distanceToEye < 18.0 && sampleCosine > 0.0)
        {
            ScreenHit occluder;
            blocked = ScreenContact(r.relativeOrigin,direction,min(maxRayDistance,1.25),occluder);
            if (blocked) CountEvent(67);
        }
        if (!blocked && sampleCosine > 0.0)
            blocked = SunShadowSegment(sunHint, origin, direction, min(55.0, maxRayDistance), building);
        if (blocked)
        {
            const float shadow = 0.40 * direct / (direct + RadiancePeak(ambientColor) * ambientScale + 0.05);
            result = BlockedSunLighting(asuint(shadow),building,result.shadowState);
        }
        else if (sampleCosine > 0.0 && distanceToEye < 20.0 && budgetPressure < 0.75)
        {
            RayDesc paneRay;
            paneRay.Origin = origin;
            paneRay.Direction = direction;
            paneRay.TMin = 0.04;
            paneRay.TMax = min(maxRayDistance, 45.0);
            const float3 absorption = (1.0 - SunThroughGlass(paneRay)) * sunColor *
                (0.32 * sunIntensity * sampleCosine);
            const uint3 bits = asuint(absorption);
            result = TransmittedSunLighting(bits.x,bits.y,bits.z,result.shadowState);
        }
        if (blockerCount && sunHint != (high & ShadowKeyMask))
            shadowBlockers[sunSlot] = UpdateSunKey(high,sunHint);
    }
    sunLighting[ReceiverIndex(id.xy)] = result;
}

[numthreads(8, 8, 1)]
void TraceLocalShadows(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy * 2u >= renderSize)) return;
    const uint2 slot = uint2(id.x * 2u,id.y);
    const uint2 sunSlot = slot + uint2(1u,0u);
    if (!(passOptions.w & SunShadowPass)) ResetShadowKeys(slot);
    if (flags & FlagReservoirs) reservoirs[slot] = 0u;
    LightingReceiver r;
    if (!LoadLightingReceiver(id.xy,LightingHitTag(id.xy),r)) return;

    // The sun pass has already advanced the disk sampler and updated its
    // part of the shared high word, including on the first frame of a cut.
    uint index = ReceiverIndex(id.xy);
    uint shadowState;
    if (passOptions.w & SunShadowPass) shadowState = sunLighting[index].shadowState;
    else shadowState = ShadowSeed(r.pixel);
    uint2 oldKeys = 0u;
    if (blockerCount && (reuseBlockers || (passOptions.w & SunShadowPass)))
        oldKeys = uint2(shadowBlockers[slot],shadowBlockers[sunSlot]);
    uint2 hints = uint2(LocalShadowKey(oldKeys.x,oldKeys.y,0u),LocalShadowKey(oldKeys.x,oldKeys.y,1u));
    StorefrontLighting shop;
    StorefrontEmission radiance;
    float3 occlusion = LocalOcclusion(id.xy, r.pixel, r.relative, r.n, EyePosition() + r.relativeOrigin,
        shadowState, hints, shop, radiance);
    if (blockerCount)
    {
        uint low = LocalShadowKeys(hints.x,hints.y);
        uint high = SunAndLocalHigh(oldKeys.y,hints.x,hints.y);
        if (low != oldKeys.x) shadowBlockers[slot] = low;
        if (high != oldKeys.y) shadowBlockers[sunSlot] = high;
    }
    localLighting[index].localOcclusion = occlusion;
    localLighting[index].shop = shop;
    [branch] if (shop.covered) storefrontEmission[index] = radiance;
}

// Same half-resolution lattice as ShadeLighting. Motion is a private copy:
// REBLUR stabilization can write it. Never bind the host velocity as a UAV.
RWTexture2D<float> nrdDepth : register(u42);
RWTexture2D<float4> nrdNormal : register(u43);
RWTexture2D<float4> nrdVelocity : register(u44);
RWTexture2D<float4> nrdIncident : register(u45);
RWTexture2D<float4> nrdFiltered : register(u46);
RWTexture2D<float> nrdPenumbra : register(u47);
RWTexture2D<float> nrdShadowOut : register(u48);

void ClearNrdDiffuse(uint2 cell)
{
    // Adjacent valid tiles can still gather these texels. Keep every
    // input finite and tag the depth beyond the NRD denoising range.
    nrdDepth[cell] = 65504.0;
    nrdNormal[cell] = float4(0.5,0.5,1.0,0.0);
    nrdVelocity[cell] = 0.0;
    const bool checkerboard = (passOptions.w & NrdCheckerboard) != 0u;
    if (!checkerboard || NrdDiffuseActiveCell(cell.x, cell.y, frame))
        nrdIncident[uint2(NrdIncidentX(cell.x, checkerboard), cell.y)] = 0.0;
    if (passOptions.w & DenoiseSunShadow)
        nrdPenumbra[cell] = 65504.0;
}

void StoreNrdDiffuse(uint2 cell, LightingReceiver r, float3 rgb, float distanceToHit, bool writeIncident)
{
    float2 velocity;
    if (!ReadReceiverVelocity(r.pixel,velocity))
    {
        float4 clip = mul(relativeWorldToPreviousClip,float4(r.relative,1.0));
        velocity = clip.w > 0.01 ? PreviousUV(clip) - UnjitteredUV(float2(r.pixel)+0.5) : 1.0;
    }
    const float z = dot(worldToClip[3].xyz,r.relative);
    nrdDepth[cell] = z;
    // NRD R10G10B10A2 stores a rotated octahedral projection, signed
    // roughness (one for diffuse) and an optional two-bit material ID.
    float2 xy = r.n.xy / max(dot(abs(r.n),1.0),1e-6);
    float2 encoded = 0.5 + 0.5 * float2(xy.x + xy.y,xy.y - xy.x);
    nrdNormal[cell] = float4(encoded,step(0.0,r.n.z),0.0);
    nrdVelocity[cell] = float4(clamp(velocity,-1.0,1.0),0.0,0.0);
    if (!writeIncident) return;
    // REBLUR_DIFFUSE accepts demodulated YCoCg and normalized hit distance.
    // Default A=3, B=0.1, diffuse roughness=1. A miss has full distance.
    float y = dot(rgb,float3(0.25,0.5,0.25));
    float d = saturate(distanceToHit / (3.0 + 0.1 * z));
    const bool checkerboard = (passOptions.w & NrdCheckerboard) != 0u;
    nrdIncident[uint2(NrdIncidentX(cell.x, checkerboard), cell.y)] = float4(y,(rgb.r-rgb.b)*0.5,rgb.g-y,d);
}

bool WriteLightingSample(uint3 id, LightingReceiver r)
{
#ifdef DEFERRED_DIFFUSE
    // TraceDiffuseHits writes every cell with a zero sample count.
    // Only successful resampling needs to replace that tag.
    const uint tag = r.tag;
#endif
    const uint2 pixel = r.pixel;
    const float3 eye = EyePosition();
    const float3 relativePos = r.relative, n = r.n, origin = eye + r.relativeOrigin;
    const float distanceToEye = r.distanceToEye;
    const float fade = r.fade;
    const uint index = ReceiverIndex(id.xy);
    float3 windowAbsorption = 0.0;
    float sunShadow = 0.0;
    bool building = false;
    if (passOptions.w & SunShadowPass)
    {
        const SunLighting sun = sunLighting[index];
        const bool blocked = sun.blueOrTag == SunBlockerTag;
        windowAbsorption = blocked ? 0.0 : asfloat(uint3(sun.redOrShadow,sun.greenOrBuilding,sun.blueOrTag));
        sunShadow = blocked ? asfloat(sun.redOrShadow) : 0.0;
        building = blocked && sun.greenOrBuilding != 0u;
    }
    StorefrontLighting shop = (StorefrontLighting)0;
    float4 occlusion = 0.0;
    if (passOptions.w & LocalShadowPass)
    {
        occlusion.rgb = localLighting[index].localOcclusion;
        shop = localLighting[index].shop;
    }

    float3 indirect = 0.0;
    float bounceDistance = 65504.0;
    float3 glossy = 0.0, directEmission = 0.0;
    RayDesc ray = (RayDesc)0;
    HitInfo hit = (HitInfo)0;
    bool resample = false;
    uint state = Hash(pixel.x + pixel.y * renderSize.x + frame * 0x9e3779b9u);
    const bool ao = (flags & FlagAmbientOcclusion) != 0u;
    const float contactFade = ao && !(qualityFlags & DisableContactGI) ?
        1.0 - smoothstep(12.0,18.0,distanceToEye) : 0.0;
    const float visibility = ao && (flags & FlagScreenAO) ? saturate(gbufferSpecular[pixel].b) : 1.0;
#ifdef DEFERRED_DIFFUSE
    const bool skippedDiffuse = tag == CheckerboardDiffuseTag;
#else
    const bool skippedDiffuse = false;
#endif
    [branch] if (NeedsDiffuseRay(DiffuseRayReach(),visibility,contactFade))
    {
#ifdef DEFERRED_DIFFUSE
        [branch] if (giMode && !(qualityFlags & DisablePreparedReceivers))
            ray = DiffuseSegment(origin,preparedReceivers[index].direction);
        else
#endif
            ray = DiffuseRay(id.xy,origin,n);
        bool solid = false;
        bool screenHit = false;
        ScreenHit screen = (ScreenHit)0;
        if (!skippedDiffuse)
        {
            CountEvent(4);
            solid = true;
#ifdef DEFERRED_DIFFUSE
            screenHit = tag == ScreenDiffuseTag;
            if (screenHit) screen = LoadScreenDiffuse(id.xy * uint2(4,2));
            else solid = ShadeDiffuseHit(id.xy, tag, ray, budgetPressure > 0.0 || (flags & FlagAdaptive), hit);
#else
            screenHit = ScreenDiffuse(r.relativeOrigin,ray.Direction,ray.TMax,screen);
            if (!screenHit) solid = TraceDistance(ray, hit.t);
#endif
            if (screenHit) hit.t = screen.travel;
            const float hitFacing = screenHit ? screen.facing : saturate(-dot(ray.Direction,hit.worldNormal));
            if (ao)
            {
                float obscured = solid ? AmbientRayLoss * saturate(1.0 - hit.t / AmbientRayReach) : 0.0;
                if (solid && hit.t < 0.45 && contactFade > 0.0)
                {
                    // Short rays closing against the receiver have stronger
                    // contact. Keep grazing rays and native AO from doubling it.
                    float facing = (flags & FlagDiffuseGI) ? hitFacing : 1.0;
                    float close = (1.0-smoothstep(0.06,0.45,hit.t)) * contactFade;
                    obscured += AmbientContactLoss * facing * close * saturate(dot(n,ray.Direction));
                }
                float contact = ContactHorizon(pixel,relativePos,n,distanceToEye,contactFade,obscured);
                occlusion.a = ResidualOcclusion(obscured,contact,visibility);
            }
#ifdef DEFERRED_DIFFUSE
            if (solid && (flags & FlagDiffuseGI))
            {
                bounceDistance = hit.t;
                const float3 at = origin + ray.Direction * hit.t;
                float confidence = 1.0;
                float3 bounce;
                if (screenHit)
                {
                    bounce = secondaryColor[screen.pixel].rgb;
                    bounce = all(isfinite(bounce)) ? max(bounce,0.0) : 0.0;
                }
                else bounce = ShadeHit(hit, at, eye, -ray.Direction, 0.08, false, confidence);
                // Apply the host share after limiting the full bounce. Scaling a
                // bright hit first can leave both estimates at the same ceiling.
                float residual = 1.0;
                if (flags & FlagScreenGI)
                {
                    const float range = saturate(hit.t / max(0.1, screenGIRayLength));
                    const float coverage = 1.0 - smoothstep(0.75 * screenGIRange, screenGIRange, dot(worldToClip[3].xyz, relativePos));
                    residual = GiResidual(range,coverage,saturate(gridOrigin.w),confidence);
                }
                float attenuation = GiBounceGain / (1.0 + 0.08 * hit.t * hit.t);
                // Short diffuse connections preserve local colour at seams.
                if (!(qualityFlags & DisableGlossyTransfer) && hit.t < 1.2 && !hit.foliage)
                {
                    float contact = (1.0-smoothstep(0.12,1.2,hit.t))*hitFacing;
                    attenuation *= 1.0 + 0.22*contact;
                }
                const float gain = GiRadianceGain(bounce,attenuation,GiFreshLimit(attenuation));
                indirect = bounce * (gain * residual);
                // The glossy path subtracts light already present at the hit.
                // Keep the original incident colour for that comparison.
#ifndef DXR_NRD_DIFFUSE
                if (!screenHit) glossy = GlossyTransfer(hit,at,ray.Direction,hitFacing,bounce)*attenuation;
#endif
            }
#endif
        }
        else if (ao && !(passOptions.w & DenoiseDiffuseGi))
        {
            float contact = ContactHorizon(pixel,relativePos,n,distanceToEye,contactFade,0.0);
            occlusion.a = ResidualOcclusion(0.0,contact,visibility);
        }
        if ((flags & FlagEmissive) && (flags & FlagHasEmissive))
        {
            StorefrontEmission radiance = (StorefrontEmission)0;
            [branch] if (shop.covered) radiance = storefrontEmission[index];
            if (passOptions.w & DenoiseDiffuseGi)
            {
                // Keep exact storefront area/native-fill subtraction in lightingDelta.
                // Route non-negative sign and uncovered window emission into NRD so
                // checkerboard skips its extra ray traces on half the cells.
                directEmission = radiance.area - radiance.nativeFill;
                if (!skippedDiffuse)
                {
                    float t;
                    const float4 emission = TraceLightingEmission(ray,solid ? hit.t : ray.TMax,t,false);
#ifdef DXR_NRD_DIFFUSE
                    float3 guided = 0.0;
                    if (t >= 0.0)
                    {
                        indirect *= emission.a;
                        guided = emission.rgb;
                    }
                    indirect += max(max(guided, radiance.area) - radiance.area, 0.0);
#else
                    float diffuseWeight;
                    const bool needWeight = t >= 0.0;
                    float3 guided = SampleSign(pixel, origin, n, ray.Direction, state, diffuseWeight, needWeight);
                    if (t >= 0.0)
                    {
                        indirect *= emission.a;
                        glossy *= emission.a;
                        guided += emission.rgb * diffuseWeight;
                    }
                    const float3 direct = radiance.area + WindowLight(origin, n, state, shop.covered);
                    indirect += max(max(guided, direct) - radiance.area, 0.0);
#endif
                }
            }
            else
            {
                float t, diffuseWeight;
                const float4 emission = TraceLightingEmission(ray,solid ? hit.t : ray.TMax,t,false);
                const bool needWeight = t >= 0.0;
                float3 guided = SampleSign(pixel, origin, n, ray.Direction, state, diffuseWeight, needWeight);
                if (t >= 0.0)
                {
                    indirect *= emission.a;
                    glossy *= emission.a;
                    guided += emission.rgb * diffuseWeight;
                }
                // The same pane may already have contributed through either ray.
                // Use the area estimate as a floor instead of summing it twice.
                // The local pass writes both terms only for a matched pane.
                // Never read stale radiance after a light moves or disappears.
                const float3 direct = radiance.area + WindowLight(origin, n, state, shop.covered);
                directEmission = max(guided, direct) - radiance.nativeFill;
            }
        }
#if defined(DEFERRED_DIFFUSE) && !defined(DXR_NRD_DIFFUSE)
        resample = StoresGiReservoirs(giMode) && solid && !screenHit;
#endif
    }
    const LightingProjection prior = ProjectLighting(pixel,relativePos,n,resample);
#if defined(DEFERRED_DIFFUSE) && !defined(DXR_NRD_DIFFUSE)
    // Only the diffuse bounce participates. Emissive sampling and native
    // storefront corrections stay current even when the bounce is reused.
    if (resample)
        indirect = ResampleGi(id.xy,prior,origin,n,ray,hit,indirect,state,bounceDistance);
#endif
#ifdef DEFERRED_DIFFUSE
    [branch] if (passOptions.w & DenoiseDiffuseGi)
    {
        if (!all(isfinite(indirect)) || !isfinite(bounceDistance)) return false;
        const bool checkerboard = (passOptions.w & NrdCheckerboard) != 0u;
        StoreNrdDiffuse(id.xy,r,max(indirect,0.0)*fade,bounceDistance,
            !checkerboard || NrdDiffuseActiveCell(id.x,id.y,frame));
        indirect = 0.0;
        if (passOptions.w & DenoiseSunShadow)
            nrdPenumbra[id.xy] = sunShadow > 0.0 ? (building ? 0.25 : 0.04) : 65504.0;
    }
#endif
    const bool separateGloss = (passOptions.w & SeparateGlossyGi) != 0u;
    indirect += directEmission + (separateGloss ? 0.0 : glossy);
    if (areaCount && (flags & FlagEmissive))
        indirect += EditedLight(origin,n,state);
    if (flags & FlagProbes)
    {
        const float3 probes = ProbeLight(eye + relativePos, n);
        const float screenWeight = (flags & FlagScreenGI) ? saturate(gridOrigin.w) : 0.0;
        indirect += probes * ReceiverProbeGain((flags & FlagDiffuseGI) != 0u,screenWeight);
    }
    if (passOptions.w & HasReceiverMaterials)
    {
        // Reserve headroom for the sun and for the dedicated fill pass.
        occlusion.rgb = min(occlusion.rgb,0.65-sunShadow) * (1.0-shop.shadow);
        occlusion *= fade;
    }
    else sunShadow += occlusion.r + occlusion.a;
    const float shadow = shop.shadow + (1.0 - shop.shadow) * min(sunShadow, 0.65);
    const float4 result = float4(indirect - windowAbsorption - shop.absorption, shadow) * fade;
    if (!all(isfinite(result)) || !all(isfinite(occlusion))) return false;
    if (separateGloss)
    {
        if (!all(isfinite(glossy))) return false;
        if ((flags & FlagProfile) && any(glossy > 0.0)) CountEvent(91);
        StoreGlossyGi(id.xy,glossy*fade,prior);
    }
    float4 filtered = result;
    float4 fastSample = float4(0,0,0,MissingLightingSample);
    if (flags & FlagLightingHistory)
        filtered = AccumulateLighting(id.xy, pixel, relativePos, n, result, building, prior, occlusion, fastSample);
    StoreReceiverOcclusion(id.xy,occlusion);
    if (passOptions.y) fastLighting[id.xy] = fastSample;
    lightingDelta[id.xy] = filtered;
    return true;
}

[numthreads(8, 8, 1)]
void ShadeLighting(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex)
{
    RecordWave(id,LightingWave);
    uint tag = 0u;
#ifdef DEFERRED_DIFFUSE
    // Keep miss and inactive lanes together. Move the tag with its owner
    // before any lane can overwrite its hit with a completed GI reservoir.
    // The high byte is free until resampling. Edge lanes join all barriers.
    if (!(disabledOptimizations & DisableSort) && giMode)
    {
        if (!lane) materialCounts = 0u;
        const bool valid = all(id.xy * 2u < renderSize);
        [branch] if (valid) tag = LightingHitTag(id.xy);
        GroupMemoryBarrierWithGroupSync();
        uint count;
        const uint rank = MaterialRank(DiffuseShadeBin(tag),valid,count);
        if ((flags & FlagProfile) && !lane)
        {
            InterlockedAdd(workList[86],1u);
            const uint4 counts = (uint4(materialCounts,materialCounts,materialCounts,materialCounts) >>
                uint4(0,8,16,24)) & 255u;
            if (max(max(counts.x,counts.y),max(counts.z,counts.w)) < count)
                InterlockedAdd(workList[87],1u);
            InterlockedAdd(workList[88],counts.y);
            InterlockedAdd(workList[89],counts.z);
            InterlockedAdd(workList[90],counts.w);
        }
        if (valid) materialOrder[rank] = (lane << GiCountShift) | tag;
        GroupMemoryBarrierWithGroupSync();
        if (lane >= count) return;
        const uint job = materialOrder[lane];
        const uint owner = job >> GiCountShift;
        id.xy = (id.xy & ~7u) + uint2(owner & 7u, owner >> 3u);
        tag = job & 0x00ffffffu;
    }
    else
#endif
    {
        if (any(id.xy * 2u >= renderSize)) return;
        tag = LightingHitTag(id.xy);
    }
    const bool eager = (disabledOptimizations & DisableLightingStores) != 0u;
    LightingReceiver r;
    if (!LoadLightingReceiver(id.xy,tag,r))
    {
        if (passOptions.w & DenoiseDiffuseGi) ClearNrdDiffuse(id.xy);
        if (r.tag == ReusedDiffuseTag) return;
        // Resolve tests LightSurface first. Future history reads validate
        // the surface depth before using colour, variance or visibility.
        // A failed sample on a real receiver still needs all four clears.
        if (!eager && r.tag == NoLightingReceiverTag)
        {
            if (flags & FlagLightingHistory) lightingSurface[id.xy] = 0.0;
        }
        else ClearLightingSample(id.xy);
        return;
    }
    // The direct passes initialize their own reservoirs and blocker keys.
    if (eager) ClearLightingSample(id.xy);
    const bool written = WriteLightingSample(id,r);
    if (!written)
    {
        if (passOptions.w & DenoiseDiffuseGi) ClearNrdDiffuse(id.xy);
        if (!eager) ClearLightingSample(id.xy);
    }
}
