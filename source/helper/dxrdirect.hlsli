struct LightEvalOptions
{
    bool reflection;
    bool storefront;
    bool probePass;
    bool directOnly;
    bool diffuseBounce;
    float ambientWeight;
    float emitterWeight;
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

float3 RebuiltLight(HitInfo hit, float3 worldPos, float3 viewDir, LightEvalOptions options)
{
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
    const float shadowOffset = OriginBias(worldPos,hit.t);
    const float shadowMin = shadowOffset*0.5;
    const float3 lift = RayFace(hit)*shadowOffset;

    // Ambient hemisphere from the environment inputs
    const float hemiDown = saturate(-normal.z * 0.5 + 0.5);
    float3 diffuse = albedo * ambientColor * lerp(1.0, 0.85, hemiDown) * ambientScale;
    float3 highlight = 0.0;
    const bool nativePaint = reflection && (hit.family & 2048u) && !hit.customPbr && paintCurve.z > 0.0;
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
        if (reflection && hit.t < 10.0 && budgetPressure < 0.5)
        {
            bool tetra = false;
            bounce = ProbeLight(worldPos,normal,tetra);
        }
        else
            bounce = CachedBounce(worldPos,normal);
        diffuse += ProbeBounceWeight * (1.0-hit.metallic) * saturate(albedo) * bounce;
    }

    // Sun / moon directional light matching deferred_lighting (albedo * c18.xyz * c18.w * nl, no / PI)
    if (sunIntensity > 0.0)
    {
        const float nl = dot(normal, sunDirection);
        float3 sunOrigin = worldPos + lift;
        float sunVis = 0.0;
        if (nl > 0.0)
        {
            sunVis = SecondaryShadow(sunOrigin, sunDirection, min(maxRayDistance, 120.0), 0u, probePass, shadowMin) ? 0.0 : 1.0;
        }
        if (sunVis > 0.0)
        {
            float3 sunLight = sunColor * sunIntensity * sunVis * TerminatorWeight(hit,sunDirection);
#ifndef DXR_COMPACT_TRACE
            if (!(qualityFlags & 2u) && !diffuseBounce && hit.vehicleOwner && !nativePaint && reflection && hit.t < 24.0)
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
                separateLight += pSun;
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
                diffuse += sDiff;
                highlight += sSpec;
            }
        }
        else
        {
            bool skin = (hit.family & 1u) && nl <= 0.0 && nl > -0.35;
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
                        diffuse += transmission*sunColor*sunIntensity*((-nl)*0.45+fwd*0.55);
                    }
                }
            }
        }
    }

#ifndef DXR_COMPACT_TRACE
    // Keep four exact lights and stream displaced ranks into one reservoir.
    uint4 best = 0xffffffffu;
    float4 bestScore = 0.0;
    float4 bestAtten = 0.0;
    uint state =
        Hash(asuint(worldPos.x) ^ Hash(asuint(worldPos.y) ^ Hash(asuint(worldPos.z) ^ (frame * 0x9e3779b9u))));
    const uint lastRank = 3u;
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
    [loop] while (NextLight(iter,i))
    {
        const LocalLight light = lights[i];
        const float3 toLight = light.position - worldPos;
        const float distSq = dot(toLight, toLight);
        const float x = distSq * light.inverseRadius * light.inverseRadius;
        if (x >= 1.0 || distSq <= 0.04) continue;

        // Both spot and point-fill lobes vanish at 1 - sqrt(1/3).
        // Wrapped point fills still reach the full radius.
        if (x >= 0.42265 && ((light.flags & LightFlagSpot) ||
            (light.flags & (LightFlagFill | LightFlagWrappedFill)) == LightFlagFill))
        {
            continue;
        }
        const float invDist = rsqrt(distSq);
        const float3 dir = toLight * invDist;
        const float falloff = 1.0 - x;
        if (light.flags & LightFlagFill)
        {
            float litFill = FillPower(light,falloff,dot(normal,dir));
            diffuse += albedo * light.color * litFill;
            continue;
        }
        const float attenDist = RangeAttenuation(light, falloff);
        if (attenDist <= 0.0) continue;

        const float atten = DirectAttenuation(light, normal, dir, attenDist);
        if (atten <= 0.0) continue;
#ifdef DXR_COMPACT_TRACE
        // Driver fallback. Keep direct lighting without the extra local shadow and sign rays.
        diffuse += albedo * light.color * atten;
#else
        // Small phased sources can sit next to their own housing. Test the
        // centre every frame so neither rank changes nor area jitter blink them.
        if (light.flags & LightFlagEmergency)
        {
            float3 fromSurface = toLight-lift;
            float reach = length(fromSurface);
            if (!SecondaryShadow(worldPos+lift,fromSurface/max(reach,1e-5),
                ShadowReach(reach,0.35),1u,probePass,shadowMin))
            {
                float3 rad = light.color * atten;
                ShadeLocalMaterial(hit,worldPos,viewDir,dir,rad,f0,hitRoughness,diffuse,highlight);
            }
            continue;
        }
        float score = RadiancePeak(light.color) * atten;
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
            if (storefront)
            {
                const float3 rad = lights[idx].color * aVal;
                diffuse += albedo * rad;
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
    // Use the same shadow radius across ranks to avoid visibility changes
    // under subpixel jitter. Secondary rays test the dominant source.
    // Ranks are sorted. Share one shadow and pane traversal across them.
    [loop]
    for (uint rank = 0; rank < 4; ++rank)
    {
        if (bestScore[rank] <= 0.002) break;
        const LocalLight light = lights[best[rank]];
        const float3 toLight = light.position - worldPos;
        const float dist = length(toLight);
        const float areaRadius = LampRadius(light);
        float3 rad = light.color * bestAtten[rank];
        const bool shadowTest = rank == 0u && hit.t < 50.0;
        if (shadowTest)
        {
            float3 samplePos = light.position;
            float3 shadowOrigin = worldPos + lift;
            const float3 toSample = samplePos - shadowOrigin;
            const float sampleDist = length(toSample);
            float3 shadowDir = toSample / max(sampleDist,1e-5);
            float limit = ShadowReach(sampleDist,0.35);
            if (SecondaryShadow(shadowOrigin,shadowDir,limit,1u,probePass,shadowMin))
            {
                continue;
            }
            if (hit.t < 20.0 && sampleDist > 0.4 && !diffuseBounce && hitRoughness < 0.35 && budgetPressure < 0.5)
            {
                rad *= LightTransmission(shadowOrigin,shadowDir,shadowMin,limit);
            }
        }
        const float3 lDir = toLight / max(dist, 1e-4);
        float areaRough = saturate(hitRoughness + areaRadius / max(2.0 * dist, 0.5));
        ShadeLocalMaterial(hit,worldPos,viewDir,lDir,rad,f0,areaRough,diffuse,highlight);
    }
    if (emitterWeight > 0.0 && (!diffuseBounce || !directOnly) && (flags & FlagEmissive) && (flags & FlagHasEmissive))
    {
        float unused, scale;
        float4 guide;
        diffuse += emitterWeight * albedo * SampleEmitter(worldPos+lift,normal,0.0,state,unused,false,
            0.0,scale,guide,EmitterReach);
        reservoirTotal *= scale;
    }
    if (chosen != 0xffffffffu && chosenScore > 0.002 && reservoirTotal > 0.0)
    {
        const LocalLight light = lights[chosen];
        const float3 toLight = light.position - worldPos;
        const float dist = length(toLight);
        float3 fromSurface = toLight-lift;
        float reach = length(fromSurface);
        float3 shadowDir = fromSurface/max(reach,1e-5);
        float limit = ShadowReach(reach,0.35);
        float visibility = (hit.t >= 35.0) ? 1.0 : -1.0;
        if (visibility < 0.0)
        {
            bool blocked = SecondaryShadow(worldPos+lift,shadowDir,limit,1u,probePass,shadowMin);
            visibility = blocked ? 0.0 : 1.0;
        }
        if (visibility > 0.0)
        {
            float3 rad = light.color * (visibility * chosenAtten * reservoirTotal / chosenScore);
            ShadeLocalMaterial(hit,worldPos,viewDir,toLight/max(dist,1e-4),rad,f0,hitRoughness,diffuse,highlight);
        }
    }
#endif

    if (areaCount && (flags & FlagEmissive))
    {
        uint areaSeed = Hash(asuint(worldPos.x) ^ Hash(asuint(worldPos.y)) ^ asuint(worldPos.z) ^ frame);
        diffuse += albedo * EditedLight(worldPos+lift,normal,areaSeed,shadowMin);
    }

    // Hue-preserving specular rolloff (FEAR 6ed9d59 / 0605663)
    float specScale = 0.15 / (1.0 + RadiancePeak(highlight) * 0.18);
    highlight *= specScale;
    const float3 ibl = SurfaceSkySpecular(normal,viewDir,hitRoughness,f0);
    return max(diffuse * (1.0 - f0) * (1.0 - hit.metallic) + highlight + ibl * environmentWeight + separateLight, 0.0);
}
