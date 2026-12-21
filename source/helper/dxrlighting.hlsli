// The direct passes share the same receiver and reuse decision with GI.
// Only the final pass consumes the hit tag and writes temporal history.
struct LightingReceiver
{
    uint2 pixel;
    float3 relative;
    float3 n;
    float3 origin;
    float distanceToEye;
    float fade;
    uint tag;
};

bool LoadLightingReceiver(uint2 cell, bool directOnly, out LightingReceiver r)
{
    r = (LightingReceiver)0;
    if (giMode)
    {
        r.tag = giReservoirs[cell * uint2(4,2) + uint2(3,0)];
        // Only the final pass needs a surface when copying previous lighting.
        if (r.tag == InvalidDiffuseTag || (directOnly && r.tag == ReusedDiffuseTag)) return false;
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
        if (!(packed & LightSurface)) return false;
        bool valid;
        r.relative = RelativeWorldAt(int2(r.pixel), valid);
        if (!valid) return false;
        r.n = ReceiverNormal(packed,FacingGBufferNormal(int2(r.pixel),r.relative));
    }
    r.distanceToEye = length(r.relative);
    r.fade = 1.0 - smoothstep(65.0 - 30.0 * budgetPressure, 100.0 - 40.0 * budgetPressure, r.distanceToEye);
    r.origin = EyePosition() + (r.relative + r.n * max(0.035, r.distanceToEye * 0.001));
    return r.fade > 0.0;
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
    if (!LoadLightingReceiver(id.xy,true,r)) return;
    const uint2 pixel = r.pixel;
    const float3 relativePos = r.relative, n = r.n, origin = r.origin;
    const float3 eye = EyePosition();
    const float distanceToEye = r.distanceToEye;
    float3 windowAbsorption = 0.0;
    float sunShadow = 0.0;
    bool building = false;
    uint shadowState = ShadowSeed(pixel);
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
            direction = normalize(direction + LightDisk(direction, shadowState) * SunTangent());
        const float sampleCosine = saturate(dot(n, direction));
        bool blocked = ReuseBuildingShadow(pixel, relativePos, n);
        if (!blocked && distanceToEye < 18.0 && sampleCosine > 0.0)
        {
            ScreenHit occluder;
            blocked = ScreenContact(origin-eye,direction,min(maxRayDistance,1.25),occluder);
            if (blocked) CountEvent(67);
        }
        if (!blocked && sampleCosine > 0.0)
            blocked = SunShadowSegment(sunHint, origin, direction, min(120.0, maxRayDistance), building);
        if (blocked)
            sunShadow = 0.40 * direct / (direct + RadiancePeak(ambientColor) * ambientScale + 0.05);
        else if (sampleCosine > 0.0 && budgetPressure < 0.75)
        {
            RayDesc paneRay;
            paneRay.Origin = origin;
            paneRay.Direction = direction;
            paneRay.TMin = 0.04;
            paneRay.TMax = min(maxRayDistance, 45.0);
            windowAbsorption = (1.0 - SunThroughGlass(paneRay)) * sunColor *
                (0.32 * sunIntensity * sampleCosine);
        }
        if (blockerCount && sunHint != (high & ShadowKeyMask))
            shadowBlockers[sunSlot] = UpdateSunKey(high,sunHint);
    }
    uint index = ReceiverIndex(id.xy);
    sunLighting[index].windowAbsorption = windowAbsorption;
    sunLighting[index].sunShadow = sunShadow;
    sunLighting[index].building = building ? 1u : 0u;
    if (passOptions.w & LocalShadowPass) sunLighting[index].shadowState = shadowState;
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
    if (!LoadLightingReceiver(id.xy,true,r)) return;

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
    float3 occlusion = LocalOcclusion(id.xy, r.pixel, r.relative, r.n, r.origin, shadowState, hints, shop, radiance);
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

bool WriteLightingSample(uint3 id)
{
    LightingReceiver r;
    bool valid = LoadLightingReceiver(id.xy,false,r);
#ifdef DEFERRED_DIFFUSE
    const uint2 hitTag = id.xy * uint2(4,2) + uint2(3,0);
    const uint tag = r.tag;
    if (!valid || tag == ReusedDiffuseTag) giReservoirs[hitTag] = 0u;
#endif
    if (!valid) return false;
    const uint2 pixel = r.pixel;
    const float3 relativePos = r.relative, n = r.n, origin = r.origin;
    const float3 eye = EyePosition();
    const float distanceToEye = r.distanceToEye;
    const float fade = r.fade;
#ifdef DEFERRED_DIFFUSE
    if (tag == ReusedDiffuseTag)
    {
        lightingDelta[id.xy] = previousLighting[id.xy];
        fastLighting[id.xy] = oldFastLighting[id.xy];
        if (passOptions.w & HasReceiverMaterials)
            receiverMaterials[VisibilityIndex(id.xy,parity)] = receiverMaterials[VisibilityIndex(id.xy,parity ^ 1u)];
        float luma = dot(max(sceneColor[pixel].rgb, 0.0), float3(0.2126,0.7152,0.0722));
        lightingSurface[id.xy] = float4(PackOctNormal(n), dot(worldToClip[3].xyz, relativePos), luma);
        CountEvent(60);
        return true;
    }
#endif
    const uint index = ReceiverIndex(id.xy);
    float3 windowAbsorption = 0.0;
    float sunShadow = 0.0;
    bool building = false;
    if (passOptions.w & SunShadowPass)
    {
        windowAbsorption = sunLighting[index].windowAbsorption;
        sunShadow = sunLighting[index].sunShadow;
        building = sunLighting[index].building != 0u;
    }
    StorefrontLighting shop = (StorefrontLighting)0;
    float4 occlusion = 0.0;
    if (passOptions.w & LocalShadowPass)
    {
        occlusion.rgb = localLighting[index].localOcclusion;
        shop = localLighting[index].shop;
    }

    float3 indirect = 0.0;
    float giReuse = 0.0;
    float3 glossy = 0.0, directEmission = 0.0;
    RayDesc ray = (RayDesc)0;
    HitInfo hit = (HitInfo)0;
#ifdef DEFERRED_DIFFUSE
    bool resample = false;
#endif
    uint state = Hash(pixel.x + pixel.y * renderSize.x + frame * 0x9e3779b9u);
    [branch] if (DiffuseRayReach() > 0.0)
    {
#ifdef DEFERRED_DIFFUSE
        [branch] if (giMode && !(qualityFlags & DisablePreparedReceivers))
            ray = DiffuseSegment(origin,preparedReceivers[index].direction);
        else
#endif
            ray = DiffuseRay(id.xy,origin,n);
        CountEvent(4);
        bool solid = true;
        ScreenHit screen = (ScreenHit)0;
#ifdef DEFERRED_DIFFUSE
        bool screenHit = tag == ScreenDiffuseTag;
        if (screenHit) screen = LoadScreenDiffuse(id.xy * uint2(4,2));
        else solid = ShadeDiffuseHit(id.xy, tag, ray, budgetPressure > 0.0 || (flags & FlagAdaptive), hit);
        giReservoirs[hitTag] = 0u;
#else
        bool screenHit = ScreenDiffuse(ray,screen);
        if (!screenHit) solid = TraceDistance(ray, hit.t);
#endif
        if (screenHit) hit.t = screen.travel;
        const float hitFacing = screenHit ? screen.facing : saturate(-dot(ray.Direction,hit.worldNormal));
        if (flags & FlagAmbientOcclusion)
        {
            // The blue G-buffer channel already includes material and screen-space visibility.
            const float visibility = (flags & FlagScreenAO) ? saturate(gbufferSpecular[pixel].b) : 1.0;
            float obscured = solid ? 0.35 * saturate(1.0 - hit.t / 1.8) : 0.0;
            if (solid && !(qualityFlags & DisableContactGI) && hit.t < 0.45 && distanceToEye < 18.0)
            {
                // Short rays closing against the receiver have stronger
                // contact. Keep grazing rays and native AO from doubling it.
                float facing = (flags & FlagDiffuseGI) ? hitFacing : 1.0;
                float close = (1.0-smoothstep(0.06,0.45,hit.t)) * (1.0-smoothstep(12.0,18.0,distanceToEye));
                obscured += 0.14 * facing * close * saturate(dot(n,ray.Direction));
            }
            float contact = ContactHorizon(pixel,relativePos,n,distanceToEye);
            occlusion.a = ResidualOcclusion(obscured,contact,visibility);
        }
#ifdef DEFERRED_DIFFUSE
        if (solid && (flags & FlagDiffuseGI))
        {
            const float3 at = origin + ray.Direction * hit.t;
            float confidence = 1.0;
            float3 bounce;
            if (screenHit)
            {
                bounce = (flags & FlagHasGlassSceneColor) ? glassSceneColor[screen.pixel].rgb : sceneColor[screen.pixel].rgb;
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
            indirect = LimitGiRadiance(bounce, GiIncidentLimit) * (attenuation * residual);
            // The glossy path subtracts light already present at the hit.
            // Keep the original incident colour for that comparison.
            if (!screenHit) glossy = GlossyTransfer(hit,at,ray.Direction,hitFacing,bounce)*attenuation;
        }
#endif
        if ((flags & FlagEmissive) && (flags & FlagHasEmissive))
        {
            float t, diffuseWeight;
            const float4 emission = TraceLightingEmission(ray,solid ? hit.t : ray.TMax,t,false);
            const bool needWeight = (disabledOptimizations & DisableSignWeights) || t >= 0.0;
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
            StorefrontEmission radiance = (StorefrontEmission)0;
            [branch] if (shop.covered) radiance = storefrontEmission[index];
            const float3 direct = radiance.area + WindowLight(origin, n, state, shop.covered);
            directEmission = max(guided, direct) - radiance.nativeFill;
        }
#ifdef DEFERRED_DIFFUSE
        resample = giMode && solid && !screenHit;
#endif
    }
    const LightingProjection prior = ProjectLighting(pixel,relativePos,n);
#ifdef DEFERRED_DIFFUSE
    // Only the diffuse bounce participates. Emissive sampling and native
    // storefront corrections stay current even when the bounce is reused.
    if (resample)
        indirect = ResampleGi(id.xy,prior,origin,n,ray,hit,indirect,state,giReuse);
#endif
    indirect += directEmission + glossy;
    if (areaCount && (flags & FlagEmissive))
        indirect += EditedLight(origin,n,state);
    if (flags & FlagProbes)
    {
        const float3 probes = ProbeLight(eye + relativePos, n, false);
        // Keep short-range path detail when the per-pixel integrator is also enabled.
        const float screenWeight = (flags & FlagScreenGI) ? saturate(gridOrigin.w) : 0.0;
        const float gain = (flags & FlagDiffuseGI) ? 0.08 : lerp(0.24, 0.08, screenWeight);
        indirect += probes * gain * (1.0 - giReuse);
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
    float4 filtered = result;
    float4 fastSample = float4(0,0,0,-1);
    if (flags & FlagLightingHistory)
        filtered = AccumulateLighting(id.xy, pixel, relativePos, n, result, building, prior, occlusion, fastSample);
    StoreReceiverOcclusion(id.xy,occlusion);
    if (passOptions.y) fastLighting[id.xy] = fastSample;
    lightingDelta[id.xy] = filtered;
    return true;
}

[numthreads(8, 8, 1)]
void ShadeLighting(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy * 2u >= renderSize)) return;
    // The direct passes initialize their own reservoirs and blocker keys.
    const bool eager = (disabledOptimizations & DisableLightingStores) != 0u;
    if (eager) ClearLightingSample(id.xy);
    const bool written = WriteLightingSample(id);
    if (!written && !eager) ClearLightingSample(id.xy);
}
