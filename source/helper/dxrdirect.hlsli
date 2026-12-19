struct LightEvalOptions
{
    bool primary;
    bool reflection;
    bool storefront;
    bool probePass;
    bool directOnly;
    bool diffuseBounce;
    float ambientWeight;
    float emitterWeight;
    uint pixelIndex;
};

LightEvalOptions SurfaceLightOptions(bool reflection = false, bool storefront = false)
{
    LightEvalOptions o = (LightEvalOptions)0;
    o.reflection = reflection;
    o.storefront = storefront;
    o.ambientWeight = 1.0;
    o.emitterWeight = 1.0;
    return o;
}

LightEvalOptions PrimaryLightOptions(uint pixelIndex, bool directOnly = false, float ambient = 1.0)
{
    LightEvalOptions o = SurfaceLightOptions();
    o.primary = true;
    o.pixelIndex = pixelIndex;
    o.directOnly = directOnly;
    o.ambientWeight = ambient;
    o.emitterWeight = ambient;
    return o;
}

#if defined(DXR_RASTER) && !defined(DXR_COMPACT_TRACE)
bool HintableLamp(LocalLight l)
{
    return !(l.flags & (LightFlagFill | LightFlagVehicle | LightFlagWindow | LightFlagEmergency | LightFlagFixedSource))
        && l.halfSpacing == 0.0;
}

uint LampHintStamp(LocalLight l, float3 receiver)
{
    // PreviousLamp already checks depth, surface class and normal. Bound
    // motion in world space too. The stamp is a filter, never proof of a hit.
    uint3 cell = asuint(int3(floor(receiver*4.0)));
    uint3 pos = asuint(l.position);
    return Hash(cell.x ^ Hash(cell.y ^ Hash(cell.z)) ^ pos.x ^ Hash(pos.y ^ Hash(pos.z)) ^
        asuint(l.inverseRadius) ^ uint(l.pad.y)) & 65535u;
}

uint PreviousBlockedLamp(float3 receiver)
{
    uint word = gLampHistory.x;
    if (!LampHintLife(word) || !gLampBlocker || gMovingBlocker) return 256u;
    uint id = CurrentLightIndex(word&255u);
    if (id >= lightCount) return 256u;
    LocalLight l = lights[id];
    if (!HintableLamp(l) || LampHintStamp(l,receiver) != (word>>16u)) return 256u;
    return id;
}

bool StaticLampFace(uint key)
{
    if (!key || key > 65535u || (key-1u)/4u >= sceneInstanceCount) return false;
    uint info = instanceMeta.Load(((key-1u)/4u)*MetaStride+MetaBlockerInfo);
    return (info & 1u) && (info >> 1u);
}
#endif

float3 RebuiltLight(HitInfo hit, float3 worldPos, float3 viewDir, LightEvalOptions options)
{
    const bool primary = options.primary;
    const bool reflection = options.reflection;
    const bool storefront = options.storefront;
    const bool probePass = options.probePass;
    const bool directOnly = options.directOnly;
    const bool diffuseBounce = options.diffuseBounce;
    const float ambientWeight = options.ambientWeight;
    const float emitterWeight = options.emitterWeight;
    const float3 normal = hit.worldNormal;
    const float3 albedo = hit.albedo;
    const float3 f0 = lerp(hit.specular.xxx, saturate(albedo), hit.metallic);
    const float hitRoughness = hit.roughness;
    // Centimetre-scale world biases skip noses, brows and hair cards.
    const bool fine = primary && (giMode & RasterIndependent) && (hit.family & (1u | 16384u));
    const float shadowOffset = OriginBias(worldPos,hit.t);
    const float shadowMin = shadowOffset*0.5;
    const float3 lift = RayFace(hit)*shadowOffset;

    // Ambient hemisphere from the environment inputs
    const float hemiDown = saturate(-normal.z * 0.5 + 0.5);
    float3 diffuse = albedo * ambientColor * lerp(1.0, 0.85, hemiDown) * ambientScale;
    float3 highlight = 0.0;
    const bool nativePaint = !(giMode & RasterIndependent) && (reflection || primary) && (hit.family & 2048u) && !hit.customPbr && paintCurve.z > 0.0;
    float3 separateLight = 0.0;
    if (nativePaint)
    {
        separateLight = albedo * max(0.0, paintAmbient + hemiDown * paintHemisphere);
        diffuse = 0.0;
    }

    // A continuation ray supplies the hemisphere at non-terminal path vertices.
    float environmentWeight = directOnly ? 0.0 : ambientWeight;
    diffuse *= environmentWeight;
    separateLight *= environmentWeight;

    // Feed a bounded diffuse fraction back into the next generation.
    // The local albedo transfers hue. Metallic and specular energy stay out.
    if (!directOnly && probeHistory && !(qualityFlags & 1u) && hit.t < 36.0)
    {
        float3 bounce;
        if ((primary || reflection) && hit.t < 10.0 && budgetPressure < 0.5)
        {
            bool tetra = false;
#ifdef DXR_RASTER
            tetra = (hybridInfo.x & HybridGI) && primary && hit.staticBuilding && !hit.dynamic && !hit.foliage &&
                !hit.ticker && !hit.emissionChanged &&
                !hit.customPbr && !hit.vehicleOwner && !hit.coatCode && !hit.flakes &&
                !(hit.family & (1u|2048u|4096u|16384u)) && hit.roughness >= 0.449 &&
                hit.specular <= 0.06 && hit.metallic <= 0.01 && (hit.dry || wetness <= 0.05);
            if (tetra) ProfileEvent(46u);
            else ProfileEvent(47u);
#endif
            bounce = ProbeLight(worldPos,normal,tetra);
        }
        else
            bounce = CachedBounce(worldPos,normal);
        diffuse += ProbeBounceWeight * (1.0-hit.metallic) * saturate(albedo) * bounce;
    }

    // Sun / moon directional light matching deferred_lighting (albedo * c18.xyz * c18.w * nl, no / PI)
    gDeferredSunHitDist = 0.0;
    gDeferredSunLight = 0.0;
    if (sunIntensity > 0.0)
    {
        const float nl = dot(normal, sunDirection);
        float3 sunOrigin = worldPos + lift;
        bool nrdSigmaSun = primary && !probePass && !reflection && ((giMode & RasterNrd) != 0u);
        float sunVis = 0.0;
        // Keep the skin wrap on the same side of the surface as the
        // diffuse lobe. A second test behind the face leaves a hard seam.
        if (nl > 0.0 || (fine && (hit.family & 1u) && nl > -0.35))
        {
#if defined(DXR_RASTER) && !defined(DXR_PT_PRIMARY)
            // Keep camera and specular visibility ray traced in interactive PT.
            float mappedSun = -1.0;
            [branch] if (!probePass && (parity == 21u || (!primary && diffuseBounce)))
                mappedSun = HybridSun(sunOrigin,RayFace(hit),min(maxRayDistance,120.0),primary);
            if (nrdSigmaSun && mappedSun > 0.001 && mappedSun < 0.999)
            {
                SamplingEvent(15u);
                mappedSun = -1.0;
            }
            if (primary)
            {
                if (mappedSun >= 0.0) ProfileEvent(36u);
                else ProfileEvent(37u);
            }
            [branch] if (mappedSun >= 0.0)
            {
                SamplingEvent(SunServed);
                // PCSS is already filtered. Keep it in direct colour so SIGMA
                // cannot apply a second shadow to this receiver.
                nrdSigmaSun = false;
                gDeferredSunHitDist = 65504.0;
                sunVis = mappedSun;
                if (primary && hit.t < 14.0 && mappedSun > 0.0)
                {
                    bool building;
                    ProfileEvent(64u);
                    if (QueryBlocker(sunOrigin,sunDirection,min(maxRayDistance,0.65),building,gSunBlocker,shadowMin))
                    {
                        ProfileEvent(65u);
                        sunVis = 0.0;
                    }
                }
            }
            else
#elif defined(DXR_PT_PRIMARY)
            if (primary) ProfileEvent(37u);
#endif
            if (nrdSigmaSun)
            {
#ifdef DXR_RASTER
                ProfileEvent(66u);
#endif
                float radius = SunTangent();
                float3 up = abs(sunDirection.z) < 0.99 ? float3(0, 0, 1) : float3(1, 0, 0);
                float3 tAxis = normalize(cross(up, sunDirection));
                float3 bAxis = cross(sunDirection, tAxis);
                // Keep the sampling sequence attached to the receiver pixel.
                // The normal offset of the shadow ray can cross a pixel boundary.
                float2 disk = CameraPair(options.pixelIndex,3u,DomainSun);
                float ang = disk.x * 6.2831853;
                float rDisk = sqrt(disk.y) * radius;
                float s0, c0;
                sincos(ang, s0, c0);
                float3 jitterDir = normalize(sunDirection + (tAxis * c0 + bAxis * s0) * rDisk);
#ifdef DXR_QUEUE_SUN
                gQueueSun = true;
                gSunOrigin = sunOrigin;
                gSunDirection = jitterDir;
                gSunMinT = shadowMin;
#else
                gDeferredSunHitDist = TraceSunOccluderDist(sunOrigin, jitterDir, min(maxRayDistance, 120.0), shadowMin);
#endif
                sunVis = 1.0; // NRD SIGMA_SHADOW applies denoised shadow in ResolveNrd
            }
            else
                sunVis = SunShadowVisibility(sunOrigin, sunDirection, min(maxRayDistance, 120.0), primary && hit.t < 90.0, probePass, shadowMin);
        }
        if (sunVis > 0.0)
        {
            float3 sunLight = sunColor * sunIntensity * sunVis * CloudShadowAt(worldPos) * TerminatorWeight(hit,sunDirection);
#ifndef DXR_COMPACT_TRACE
            // Independent receivers can sit behind either type of sheet.
            // Limit the sun query to nearby panes around the receiver.
            bool localPanes = (giMode & RasterIndependent) && !probePass && hit.t < 24.0;
            if (!(qualityFlags & 2u) && (localPanes ||
                (!diffuseBounce && hit.vehicleOwner && !nativePaint && (reflection || primary) && hit.t < 24.0)))
                sunLight *= LightTransmission(sunOrigin,sunDirection,shadowMin,min(8.0,maxRayDistance));
#endif
            // The game adds the sun after the shadow test, outside the
            // generic local-light rolloff and metallic diffuse attenuation.
            if (nativePaint)
            {
                float3 base = albedo*saturate(nl*paintCurve.x+paintCurve.y) +
                    PaintSunHighlight(normal,viewDir,hitRoughness,hit.specular) +
                    MicroGlint(worldPos,normal,viewDir,sunDirection,hit.family,hit.flakes);
                float3 pSun = sunLight * (base*CoatTransmission(hit,normal,viewDir,sunDirection) +
                    ClearcoatLobe(hit,viewDir,sunDirection));
                if (nrdSigmaSun) gDeferredSunLight = pSun;
                else separateLight += pSun;
            }
            else
            {
                float baseEnergy = CoatTransmission(hit,normal,viewDir,sunDirection);
                float3 sDiff = albedo * sunLight * (max(nl,0.0)*baseEnergy);
                if (hit.family & 1u)
                    sDiff += SkinSubsurface(normal, viewDir, sunDirection, sunLight, albedo);
                float3 sSpec = sunLight * (baseEnergy*(GgxHighlight(normal,viewDir,sunDirection,f0,hitRoughness) +
                    MicroGlint(worldPos,normal,viewDir,sunDirection,hit.family,hit.flakes)) +
                    ClearcoatLobe(hit,viewDir,sunDirection));
                // Primary camera sunlight is composed outside the lamp
                // rolloff with either inline or deferred visibility.
                float3 solar = sDiff * (1.0 - f0) * (1.0 - hit.metallic) + sSpec;
#ifdef DXR_RASTER
                if (primary)
                {
                    uint channel = splitOptions.x >> 8u;
                    if (channel == CameraSunDiffuse) gCameraDirect = sDiff * (1.0-f0) * (1.0-hit.metallic);
                    if (channel == CameraSunSpecular) gCameraDirect = sSpec;
                }
#endif
                if (nrdSigmaSun) gDeferredSunLight = solar;
                else if (primary && (giMode & RasterIndependent)) separateLight += solar;
                else
                {
                    diffuse += sDiff;
                    highlight += sSpec;
                }
            }
        }
        else
        {
            bool skin = !fine && (hit.family & 1u) && nl <= 0.0 && nl > -0.35;
            [branch] if (skin || (hit.foliage && nl < 0.0))
            {
                if (!SecondaryShadow(worldPos-normal*0.04,sunDirection,min(maxRayDistance,120.0),0u,probePass))
                {
                    if (skin)
                        diffuse += SkinSubsurface(normal,viewDir,sunDirection,sunColor*sunIntensity,albedo);
                    else
                    {
                        // Thin cutout leaves transmit tinted backlight with view-dependent forward scattering.
                        float fwd = pow(saturate(dot(-viewDir,sunDirection)),3.0);
                        float3 leafTint = sqrt(saturate(albedo))*albedo;
                        float thickness = rcp(max(0.18,-nl));
                        float3 transmission = leafTint*exp(-thickness*float3(0.38,0.19,0.48));
                        diffuse += transmission*sunColor*sunIntensity*CloudShadowAt(worldPos)*((-nl)*0.45+fwd*0.55);
                    }
                }
            }
        }
    }

#ifndef DXR_COMPACT_TRACE
#ifdef DXR_RASTER
    // Remove the hemisphere, probes and any sun transmission already
    // present before the local and emissive light loops.
    if (primary && (splitOptions.x >> 8u) == CameraLocal)
        gCameraDirect = -diffuse * (1.0-f0) * (1.0-hit.metallic);
#endif
    // Reserve two exact lights when spatiotemporal resampling is available,
    // four otherwise. Stream displaced ranks into the same fresh reservoir.
    uint4 best = 0xffffffffu;
    float4 bestScore = 0.0;
    float4 bestAtten = 0.0;
    uint state = (primary && !directOnly) ? 0x9e3779b9u :
        primary ? Hash(asuint(floor(worldPos.x * 8.0)) ^ Hash(asuint(floor(worldPos.y * 8.0))) ^ asuint(floor(worldPos.z * 8.0))) :
        Hash(asuint(worldPos.x) ^ Hash(asuint(worldPos.y) ^ Hash(asuint(worldPos.z) ^ (frame * 0x9e3779b9u))));
#ifdef DXR_RASTER
    bool reference = (hybridInfo.y & ReferenceFrame) != 0u;
    bool sampled = !probePass && !storefront && !reflection &&
        (primary ? (hybridInfo.y & SampleDirect) && (giMode & RasterNrd) && !hit.dynamic &&
            !hit.foliage && !hit.vehicleOwner && !hit.coatCode && hitRoughness >= 0.45 && hit.metallic < 0.1 :
            (hybridInfo.y & SampleSecondary) != 0u);
    bool reuseBlocker = CameraExperiment(LampVisibility);
    bool guideLamps = CameraExperiment(GuideLamps);
    bool cacheLamp = sampled && primary && (giMode & RasterDirectHistory) && (reuseBlocker || guideLamps);
    uint blockedLamp = 256u;
    [branch] if (cacheLamp) blockedLamp = PreviousBlockedLamp(worldPos);
    uint guidedLamp = guideLamps ? blockedLamp : 256u;
    if (sampled)
    {
        if (primary) SamplingEvent(0u);
        else SamplingEvent(1u);
    }
#else
    const bool reference = false, sampled = false;
    const uint guidedLamp = 256u;
#endif
    bool reuseDirect = !sampled && !reference && (giMode & RasterDirectHistory) && primary;
    // Reflections keep the dominant lamp and draw one visibility-tested
    // proposal from the remaining ranks. Reference can test every lamp.
#ifdef DXR_RASTER
    bool reflectedPt = reflection && !storefront && !probePass && (giMode & RasterIndependent) && parity == 22u;
    if (reflectedPt && (hybridInfo.y & ExactReflectionLights)) reference = true;
#else
    const bool reflectedPt = false;
#endif
    // Dynamic receivers do not read lamp history. Keep their stable ranks.
    uint lastRank = reuseDirect && (giMode & RasterHistoryValid) && !hit.dynamic && hitRoughness >= 0.35 ? 1u : 3u;
    if (reflectedPt) lastRank = 0u;
    if (reuseDirect || sampled || reference)
        state = Hash(state ^ frame ^ asuint(worldPos.x) ^ Hash(asuint(worldPos.y)));
    // A vertical set of receivers can share the same x,y coordinates.
    if (sampled || reference) state = Hash(state ^ asuint(worldPos.z) ^ 0x377c92bdu);
    float reservoirTotal = 0.0;
    float chosenScore = 0.0;
    float chosenAtten = 0.0;
    uint chosen = 0xffffffffu;
#endif

#ifdef DXR_DIRECT_TRACE
    LightIterator iter = BeginLights(worldPos);
#else
    LightIterator iter = BeginLights(worldPos);
    if (!probePass) iter = BeginSurfaceLights(worldPos);
#endif
    uint i;
#ifdef DXR_COMPACT_TRACE
    [loop] while (NextLight(iter,i))
#else
    LightDraws draws = BeginDraws(iter,normal,sampled,primary,state);
    float correction;
    [loop] while (NextDraw(iter,draws,i,correction,normal,guidedLamp))
#endif
    {
        const LocalLight light = lights[i];
#ifdef DXR_RASTER
        if (!probePass) LightSample(i,primary ? 0u : 1u);
        if (primary) ProfileEvent(32u);
        else if (!probePass) ProfileEvent(44u);
#endif
        const float3 toLight = light.position - worldPos;
#ifndef DXR_COMPACT_TRACE
        // A paired spot is one submitted power split over two apertures.
        if (primary && light.halfSpacing > 0.0 && (light.flags & LightFlagSpot))
        {
            float2 side = float2(-light.direction.y,light.direction.x);
            side *= light.halfSpacing*rsqrt(max(1e-6,dot(side,side)));
            [loop] for (int aperture=0;aperture<2;++aperture)
            {
                float3 d = toLight+float3(aperture ? side : -side,0.0);
                float d2 = dot(d,d);
                float fall = 1.0-d2*light.inverseRadius*light.inverseRadius;
                if (d2 <= 0.04 || fall <= 0.0) continue;
                LightSample(i,2u);
                float3 l = d*rsqrt(d2);
                float power = DirectAttenuation(light,normal,l,RangeAttenuation(light,fall));
                if (power <= 0.0) continue;
                LightSample(i,3u);
                float3 fromSurface = d-lift;
                float reach = length(fromSurface);
                if (SecondaryShadow(worldPos+lift,fromSurface/max(reach,1e-5),
                    ShadowReach(reach,0.14),1u,false,shadowMin,i,97u)) { LightSample(i,6u); continue; }
                LightSample(i,7u);
                float3 rad = 0.5*power*light.color;
                ShadeLocalMaterial(hit,worldPos,viewDir,l,rad,f0,hitRoughness,diffuse,highlight);
            }
            continue;
        }
#endif
        const float distSq = dot(toLight, toLight);
        const float x = distSq * light.inverseRadius * light.inverseRadius;
        if (x >= 1.0 || distSq <= 0.04) continue;

        // PointFillAttenuation reaches zero well before the physical
        // radius. Wrapped fills and spots have a different falloff.
        if ((light.flags & (LightFlagFill | LightFlagWrappedFill | LightFlagSpot)) == LightFlagFill &&
            x >= 0.42265)
        {
#ifdef DXR_RASTER
            if (primary) ProfileEvent(38u);
#endif
            continue;
        }
        if (!probePass) LightSample(i,2u);
        const float invDist = rsqrt(distSq);
        const float3 dir = toLight * invDist;
        const float falloff = 1.0 - x;
        if (light.flags & LightFlagFill)
        {
#ifdef DXR_RASTER
            if (primary && (hybridInfo.x & HybridCensus))
            {
                FrameEvent(34u);
                if (light.flags & LightFlagWindow) FrameEvent(101u);
                if (light.flags & LightFlagOccludeFill) FrameEvent(72u);
                if (light.flags & LightFlagWrappedFill) FrameEvent(73u);
                if (light.flags & LightFlagOutdoorFill) FrameEvent(74u);
            }
#endif
#ifndef DXR_COMPACT_TRACE
            if (sampled && (light.flags & LightFlagOccludeFill))
            {
                float power = FillPower(light,falloff,dot(normal,dir));
                OfferLight(state,i,RadiancePeak(light.color)*power,power,correction,
                    reservoirTotal,chosen,chosenScore,chosenAtten);
                continue;
            }
#endif
            float litFill = VisibleFill(i,light,falloff,dot(normal,dir),worldPos,normal,probePass);
            if (!probePass && litFill>0.0)
            {
#ifdef DXR_RASTER
                if (primary && (light.flags & LightFlagWindow)) ProfileEvent(102u);
#endif
            }
            diffuse += albedo * light.color * litFill;
            continue;
        }
        const float attenDist = RangeAttenuation(light, falloff);
        if (attenDist <= 0.0) continue;

        const float atten = DirectAttenuation(light, normal, dir, attenDist);
        if (atten <= 0.0) continue;
        if (!probePass) LightSample(i,3u);
#ifdef DXR_RASTER
        if (primary && (hybridInfo.x & HybridCensus))
        {
            FrameEvent(33u);
            if (light.flags & LightFlagEmergency) FrameEvent(67u);
            if (light.flags & LightFlagFixedSource) FrameEvent(68u);
            if (light.flags & LightFlagSpot) FrameEvent(69u);
            if (light.flags & LightFlagWindow) FrameEvent(70u);
            if (light.flags & LightFlagVehicle) FrameEvent(71u);
        }
#endif
#ifdef DXR_COMPACT_TRACE
        // Driver fallback. Keep direct lighting without the extra local shadow and sign rays.
        if (!probePass) LightSample(i,7u);
        diffuse += albedo * light.color * atten;
#else
        // Small phased sources can sit next to their own housing. Test the
        // centre every frame so neither rank changes nor area jitter blink them.
        if (reference || (light.flags & LightFlagEmergency) ||
            ((giMode & RasterIndependent) && (light.flags & LightFlagFixedSource)) ||
            (primary && sampled && (light.flags & LightFlagVehicle)))
        {
            float3 fromSurface = toLight-lift;
            float reach = length(fromSurface);
            if (!SecondaryShadow(worldPos+lift,fromSurface/max(reach,1e-5),
                ShadowReach(reach,0.35),1u,probePass,shadowMin,i,primary ? 97u : (diffuseBounce ? 98u : 99u)))
            {
                if (!probePass) LightSample(i,7u);
                float3 rad = light.color * atten;
                if (reference && hit.t < 20.0 && reach > 0.4)
                    rad *= LightTransmission(worldPos+lift,fromSurface/reach,shadowMin,ShadowReach(reach,0.35));
                ShadeLocalMaterial(hit,worldPos,viewDir,dir,rad,f0,hitRoughness,diffuse,highlight);
            }
            else if (!probePass) LightSample(i,6u);
            continue;
        }
        float score = RadiancePeak(light.color) * atten;
        if (sampled)
        {
            // Enumerated lights have no tree PDF. Change the RIS target
            // only. The final estimator divides by that same target and
            // still uses the original attenuation and current visibility.
            if (!iter.sampleTree && i == guidedLamp)
            {
                score *= 0.25;
                SamplingEvent(LampDiscount);
            }
            if (CameraStudyEnabled(StudyMaterialRis))
            {
                float3 response = saturate(albedo)*(1.0-f0)*(1.0-hit.metallic)
                    + GgxHighlight(normal,viewDir,dir,f0,hitRoughness);
                score *= clamp(RadiancePeak(response),0.125,4.0);
                SamplingEvent(MaterialOffers);
            }
            OfferLight(state,i,score,atten,correction,reservoirTotal,chosen,chosenScore,chosenAtten);
            continue;
        }
        uint idx = i;
        float aVal = atten;
        if (score > bestScore[lastRank])
        {
            const uint oldIdx = best[lastRank];
            const float oldScore = bestScore[lastRank];
            const float oldAtten = bestAtten[lastRank];
            // Constant component writes avoid a dynamically indexed local array.
            // A tie keeps the earlier light ahead of the new arrival.
            [unroll] for (uint k = 3u; k > 0u; --k)
            {
                if (k > lastRank) continue;
                if (score > bestScore[k-1u])
                {
                    best[k] = best[k-1u]; bestScore[k] = bestScore[k-1u]; bestAtten[k] = bestAtten[k-1u];
                }
                else if (score > bestScore[k])
                {
                    best[k] = idx; bestScore[k] = score; bestAtten[k] = aVal;
                }
            }
            if (score > bestScore.x)
            {
                best.x = idx; bestScore.x = score; bestAtten.x = aVal;
            }
            idx = oldIdx; score = oldScore; aVal = oldAtten;
        }
        if (idx != 0xffffffffu && score > 0.0)
        {
            if ((primary && !directOnly && !reuseDirect) || storefront)
            {
                const float3 rad = lights[idx].color * aVal;
                diffuse += albedo * rad;
                if (primary)
                    highlight += rad * GgxHighlight(normal, viewDir, lights[idx].position - worldPos, f0, hitRoughness);
                continue;
            }
            reservoirTotal += score;
            if (Random(state) * reservoirTotal < score)
            {
                chosen = idx;
                chosenScore = score;
                chosenAtten = aVal;
            }
        }
#endif
    }

#ifndef DXR_COMPACT_TRACE
    float3 fixedDiffuse = diffuse;
    float3 fixedHighlight = highlight;
    // Use the same shadow radius across ranks to avoid visibility changes
    // under subpixel jitter. Secondary rays test the dominant source.
    // Ranks are sorted. Share one shadow and pane traversal across them.
    [loop]
    for (uint rank = 0; rank < 4; ++rank)
    {
        if (bestScore[rank] <= (reflectedPt ? 0.0 : 0.002)) break;
        const LocalLight light = lights[best[rank]];
        const float3 toLight = light.position - worldPos;
        const float dist = length(toLight);
        const float areaRadius = LampRadius(light);
        float3 rad = light.color * bestAtten[rank];
        const bool nrdActive = (giMode & RasterNrd) != 0u;
        const bool shadowTest = primary ? (hit.t < 55.0) : (rank == 0u && (reflectedPt || hit.t < 50.0));
        if (shadowTest)
        {
            if (reflectedPt) SamplingEvent(ReflectedDominant);
            float3 samplePos = light.position;
            if (primary && dist > areaRadius * 2.0 && (nrdActive || directOnly))
            {
                float3 lAxis = toLight / max(dist, 1e-4);
                float3 tU = normalize(abs(lAxis.z) < 0.9 ? cross(lAxis, float3(0,0,1)) : cross(lAxis, float3(1,0,0)));
                float3 tV = cross(lAxis, tU);
                // Keep later reservoir draws fixed across sampler comparisons.
                float u1 = Random(state);
                float u2 = Random(state);
#ifdef DXR_RASTER
                [branch] if (SequenceEnabled(DomainArea))
                {
                    uint pair = (rank&1u) ? 7u : 4u;
                    float2 disk = CameraPair(options.pixelIndex,pair,DomainArea,false,rank>>1u);
                    u1 = disk.x;
                    u2 = disk.y;
                    SamplingEvent(SequenceArea);
                }
#endif
                u2 *= 6.2831853;
                float r = sqrt(u1) * areaRadius;
                samplePos += (tU * cos(u2) + tV * sin(u2) * ((light.flags & LightFlagWindow) ? 0.55 : 1.0)) * r;
            }
            float3 shadowOrigin = worldPos + lift;
            const float3 toSample = samplePos - shadowOrigin;
            const float sampleDist = length(toSample);
            float3 shadowDir = toSample / max(sampleDist,1e-5);
            float limit = ShadowReach(sampleDist,0.35);
#ifdef DXR_RASTER
            // The loop rank is uniform among the lanes still participating.
            if (primary) ProfileEvent(75u+rank);
            float mappedLamp = HybridLamp(best[rank],shadowOrigin,RayFace(hit));
            if (primary)
            {
                if (mappedLamp >= 0.0) ProfileEvent(41u);
                else ProfileEvent(42u);
            }
            [branch] if (mappedLamp >= 0.0)
            {
                if (!probePass) LightSample(best[rank],4u);
                if (mappedLamp <= 0.0) { if (!probePass) LightSample(best[rank],6u); continue; }
                rad *= mappedLamp;
            }
            else if (reuseDirect && !rank && !(light.flags & LightFlagVehicle))
            {
                if (OccludesSegment(gLampBlocker,shadowOrigin,shadowDir,limit)) { ProfileEvent(43u); LightSample(best[rank],6u); continue; }
                bool building;
                CountShadowQuery(best[rank],97u);
                if (QueryBlocker(shadowOrigin,shadowDir,limit,building,gLampBlocker,shadowMin)) { LightSample(best[rank],6u); continue; }
            }
            else
#endif
            if (SecondaryShadow(shadowOrigin,shadowDir,limit,1u,probePass,shadowMin,best[rank],
                primary ? 97u : (diffuseBounce ? 98u : 99u)))
            {
                if (!probePass) LightSample(best[rank],6u);
                continue;
            }
            bool throughPane = (giMode & RasterIndependent) && rank == 0u;
            if (hit.t < 20.0 && sampleDist > 0.4 && (throughPane ||
                (!diffuseBounce && hitRoughness < 0.35 && (primary ? rank < 2u : budgetPressure < 0.5))))
            {
#ifdef DXR_RASTER
                if (primary) ProfileEvent(79u);
#endif
                rad *= LightTransmission(shadowOrigin,shadowDir,shadowMin,limit);
            }
        }
        const float3 lDir = toLight / max(dist, 1e-4);
        float areaRough = saturate(hitRoughness + areaRadius / max(2.0 * dist, 0.5));
        if (!probePass && any(rad>0.0)) LightSample(best[rank],7u);
        ShadeLocalMaterial(hit,worldPos,viewDir,lDir,rad,f0,areaRough,diffuse,highlight);
    }
#ifdef DXR_RASTER
    [branch] if (reuseDirect && !gMovingBlocker && reservoirTotal > 0.0)
    {
        // Load spatial records only after checking the temporal candidate.
        // Never skip the final visibility test on the selected connection.
        uint4 candidates = uint4(gLampHistory.x,0u,0u,0u);
        uint taps = gLampHistory.w && !CameraStudyEnabled(StudyFreshDi) ? 4u : 0u;
        uint agreement = 0u;
        const float freshTotal = reservoirTotal;
        // Each candidate represents M previous tail estimates. Re-evaluate the
        // selected lamp at this receiver and exclude its exact lights.
        uint count = 1u;
        [loop] for (uint j=0;j<taps;++j)
        {
            [branch] if (j == 1u) candidates.yzw = SpatialLamps();
            SamplingEvent(DiTap);
            uint packed = candidates[j];
            uint m = min((packed>>8u)&15u,j ? 2u : 6u);
            if (!m) continue;
            uint id = CurrentLightIndex(packed & 255u);
            if (id >= lightCount || id == best[0] || id == best[1] || id == best[2] || id == best[3]) continue;
            LocalLight l = lights[id];
            if ((l.flags & (LightFlagFill | LightFlagEmergency)) ||
                ((giMode & RasterIndependent) && (l.flags & LightFlagFixedSource)) || (l.halfSpacing > 0.0 && (l.flags & LightFlagSpot))) continue;
            float3 delta = l.position-worldPos;
            float d2 = dot(delta,delta);
            float range = 1.0-d2*l.inverseRadius*l.inverseRadius;
            if (d2 <= 0.04 || range <= 0.0) continue;
            float atten = DirectAttenuation(l,normal,delta*rsqrt(d2),RangeAttenuation(l,range));
            float score = RadiancePeak(l.color)*atten;
            // Limit stale multiplicities after a change of support or intensity.
            float proposal = score*f16tof32(packed>>16u);
            if (proposal < 0.25*freshTotal || proposal > 4.0*freshTotal) continue;
            float w = proposal*m;
            if (!isfinite(w) || w <= 0.0) continue;
            SamplingEvent(DiAccepted);
            if (id != (packed&255u)) SamplingEvent(DiRemapped);
            if (!j && gStableLampReceiver && CameraExperiment(AdaptiveDi) && HintableLamp(l))
            {
                agreement = DiAgreement(packed,proposal,freshTotal);
                taps = DiSearchCount(agreement,frame+Hash(options.pixelIndex));
                if (taps == 1u) SamplingEvent(DiReduced);
            }
            reservoirTotal += w;
            count += m;
            if (Random(state)*reservoirTotal < w)
            {
                chosen = id;
                chosenScore = score;
                chosenAtten = atten;
            }
        }
        reservoirTotal /= float(count);
        if (chosenScore > 0.002 && chosen < 256u)
        {
            if (agreement && !HintableLamp(lights[chosen])) agreement = 0u;
            gSelectedLamp = chosen | (count<<8u) | (agreement<<14u) |
                (f32tof16(min(65504.0,reservoirTotal/chosenScore))<<16u);
        }
    }
#endif
    if (emitterWeight > 0.0 && (!diffuseBounce || !directOnly) && (flags & FlagEmissive) && (flags & FlagHasEmissive))
    {
        float unused, scale;
        float4 guide;
        diffuse += emitterWeight * albedo * SampleEmitter(worldPos+lift,normal,0.0,state,unused,false,
            reuseDirect && chosenScore > 0.002 ? reservoirTotal : 0.0,scale,guide,EmitterReach);
        reservoirTotal *= scale;
    }
    if (sampled && chosen != 0xffffffffu)
    {
        const LocalLight fillLight = lights[chosen];
        if (fillLight.flags & LightFlagFill)
        {
            float3 delta = fillLight.position-worldPos;
            float d2 = dot(delta,delta);
            float falloff = 1.0-d2*fillLight.inverseRadius*fillLight.inverseRadius;
            float lit = VisibleFill(chosen,fillLight,falloff,dot(normal,delta*rsqrt(d2)),worldPos,normal,false);
            diffuse += albedo*fillLight.color*(lit*reservoirTotal/chosenScore);
#ifdef DXR_RASTER
            if (primary && lit>0.0 && (fillLight.flags & LightFlagWindow)) ProfileEvent(102u);
#endif
            chosen = 0xffffffffu;
        }
    }
    if (chosen != 0xffffffffu && chosenScore > ((sampled || reflectedPt) ? 0.0 : 0.002) && reservoirTotal > 0.0)
    {
#ifdef DXR_RASTER
        if (primary) ProfileEvent(35u);
#endif
        if (reflectedPt) SamplingEvent(ReflectedTail);
        const LocalLight light = lights[chosen];
        const float3 toLight = light.position - worldPos;
        const float dist = length(toLight);
        float3 fromSurface = toLight-lift;
        float reach = length(fromSurface);
        float3 shadowDir = fromSurface/max(reach,1e-5);
        float limit = ShadowReach(reach,0.35);
        float visibility = (!sampled && !reuseDirect && !reflectedPt && hit.t >= 35.0) ? 1.0 : -1.0;
#ifdef DXR_RASTER
        if (visibility < 0.0)
        {
            visibility = HybridLamp(chosen,worldPos+lift,RayFace(hit));
            if (!probePass && visibility>=0.0) LightSample(chosen,4u);
        }
        // Restrict shortcuts to proven occlusion. Re-intersect a current
        // static opaque face against both ends of this exact shadow ray.
        // A visible result always needs a map or the normal traversal.
        [branch] if (reuseBlocker && visibility < 0.0 && chosen == blockedLamp)
        {
            SamplingEvent(LampHintTest);
            bool unusedSpan;
            float t;
            if (StaticLampFace(gLampBlocker) &&
                OccludesSpan(gLampBlocker,worldPos+lift,shadowDir,limit,false,worldPos+lift,unusedSpan,t) &&
                t > shadowMin && !gMovingBlocker)
            {
                visibility = 0.0;
                SamplingEvent(LampHintHit);
                uint life = LampHintLife(gLampHistory.x)-1u;
                gSelectedLamp = LampHintWord(chosen,gLampHistory.x>>16u,life);
                if (!life) SamplingEvent(LampHintExpired);
            }
        }
#endif
        if (visibility < 0.0)
        {
            uint blocker;
            bool blocked = TraceSecondaryShadow(worldPos+lift,shadowDir,limit,1u,probePass,shadowMin,chosen,
                primary ? 97u : (diffuseBounce ? 98u : 99u),blocker);
            visibility = blocked ? 0.0 : 1.0;
#ifdef DXR_RASTER
            [branch] if (cacheLamp && blocked && !gMovingBlocker && HintableLamp(light) && StaticLampFace(blocker))
            {
                gLampBlocker = blocker;
                gSelectedLamp = LampHintWord(chosen,LampHintStamp(light,worldPos),3u);
                SamplingEvent(LampHintStore);
            }
#endif
        }
        if (!probePass && visibility<=0.0) LightSample(chosen,6u);
        if (visibility > 0.0)
        {
            float3 rad = light.color * (visibility * chosenAtten * reservoirTotal / chosenScore);
            // A reselected light can be on the other side of a sheet.
            // Apply transmission on the current connection after selection.
            if ((sampled || reuseDirect || reflectedPt) && hit.t < 20.0 && reach > 0.4)
                rad *= LightTransmission(worldPos+lift,shadowDir,shadowMin,limit);
            if (!probePass && any(rad>0.0)) LightSample(chosen,7u);
            ShadeLocalMaterial(hit,worldPos,viewDir,toLight/max(dist,1e-4),rad,f0,hitRoughness,diffuse,highlight);
        }
    }
#endif

    // Include the sampled finite lights in the local NRD signal.
    if (areaCount && (flags & FlagEmissive))
    {
        uint areaSeed = Hash(asuint(worldPos.x) ^ Hash(asuint(worldPos.y)) ^ asuint(worldPos.z) ^ frame);
        diffuse += albedo * EditedLight(worldPos+lift,normal,areaSeed,primary,options.pixelIndex,shadowMin);
    }

    // Hue-preserving specular rolloff (FEAR 6ed9d59 / 0605663)
    float specScale = 0.15 / (1.0 + RadiancePeak(highlight) * 0.18);
#ifndef DXR_COMPACT_TRACE
    if (primary && (giMode & RasterNrd))
    {
        float3 scattered = (diffuse - fixedDiffuse) * (1.0 - f0) * (1.0 - hit.metallic);
        float broad = smoothstep(0.25, 0.55, hitRoughness);
        gSampledLocal = max(0.0, scattered + (highlight - fixedHighlight) * (specScale * broad));
    }
#endif
    highlight *= specScale;
#ifdef DXR_RASTER
    if (primary && (splitOptions.x >> 8u) == CameraLocal)
        gCameraDirect += diffuse * (1.0-f0) * (1.0-hit.metallic) + highlight;
#endif
    const float3 ibl = SurfaceSkySpecular(normal,viewDir,hitRoughness,f0);
    // Hybrid camera mode traces glossy reflections directly, so keep analytic
    // environment weight on diffuse ambient only without double-counting sky IBL.
    const float iblWeight = (primary && ambientWeight < 1.0) ? 0.0 : environmentWeight;
    return max(diffuse * (1.0 - f0) * (1.0 - hit.metallic) + highlight + ibl * iblWeight + separateLight, 0.0);
}
