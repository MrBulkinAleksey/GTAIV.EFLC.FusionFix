struct LightEvalOptions
{
    bool reflection;
    bool storefront;
    bool probePass;
    float facadeWeight;
};

LightEvalOptions SurfaceLightOptions(bool reflection = false, bool storefront = false)
{
    LightEvalOptions o = (LightEvalOptions)0;
    o.reflection = reflection;
    o.storefront = storefront;
    return o;
}

float3 RebuiltLight(HitInfo hit, float3 worldPos, float3 viewDir, LightEvalOptions options)
{
    const bool reflection = options.reflection;
    const bool storefront = options.storefront;
    const bool probePass = options.probePass;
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
    // Apply linear visibility to the hemisphere. Direct lights may request
    // their own response below. Sun and indirect returns stay independent.
    const bool nativeWorld = reflection && (hit.family & MetaVertexVisibility) && paintCurve.z > 0.0;
    if (nativeWorld) diffuse = albedo * max(0.0,paintAmbient + hemiDown * paintHemisphere);
    diffuse *= 1.0 - hit.ambientLoss;
    float3 highlight = 0.0;
    const bool nativePaint = reflection && (hit.family & 2048u) && !hit.customPbr && paintCurve.z > 0.0;
    float3 separateLight = 0.0;
    if (nativePaint)
    {
        separateLight = albedo * max(0.0, paintAmbient + hemiDown * paintHemisphere);
        diffuse = 0.0;
    }

    // Feed a bounded diffuse fraction back into the next generation.
    // The local albedo transfers hue. Metallic and specular energy stay out.
    if (probeHistory && !(qualityFlags & DisableProbeReturn) && hit.t < 36.0)
    {
        float3 bounce;
        if (reflection && hit.t < 10.0 && budgetPressure < 0.5)
            bounce = ProbeLight(worldPos,normal);
        else
            bounce = CachedBounce(worldPos,normal);
        diffuse += ProbeBounceWeight * (1.0-hit.metallic) * saturate(albedo) * bounce;
    }

    // Sun / moon directional light matching deferred_lighting (albedo * c18.xyz * c18.w * nl, no / PI)
    if (sunIntensity > 0.0)
    {
        const float nl = dot(normal, sunDirection);
        const float3 sunOrigin = worldPos + RayFace(hit) * max(shadowOffset, 0.02);
        const float sunMinT = max(shadowMin, ShadowRayMin);
        // Front lighting and transmission are exclusive. Keep their distinct
        // origin biases and share the inlined alpha-tested shadow query.
        bool skin = (hit.family & 1u) && nl <= 0.0 && nl > -0.35;
        bool backlit = skin || (hit.foliage && nl < 0.0);
        bool visible = false;
        [branch] if (nl > 0.0 || backlit)
            visible = !SecondaryShadow(backlit ? worldPos-normal*0.04 : sunOrigin, sunDirection,
                min(maxRayDistance, (reflection || storefront) ? 120.0 : 48.0), 0u, probePass, backlit ? 0.04 : sunMinT);
        if (visible && !backlit)
        {
            float3 sunLight = sunColor * sunIntensity * TerminatorWeight(hit,sunDirection);
#if defined(DXR_NRD_DIFFUSE)
            diffuse += albedo * sunLight * max(nl, 0.0);
#else
#ifndef DXR_COMPACT_TRACE
            if (!(qualityFlags & DisableVehicleTransmission) && hit.vehicleOwner && !nativePaint && reflection && hit.t < InteriorSunTintLimit)
                sunLight *= LightTransmission(sunOrigin,sunDirection,shadowMin,min(8.0,maxRayDistance),
                    LightingDetailWeight(hit.t,InteriorSunTintLimit));
#endif
            if (!reflection && !storefront)
            {
                // Diffuse GI secondary bounces only need diffuse irradiance; skip specular lobes and microglint.
                diffuse += albedo * sunLight * max(nl, 0.0);
            }
            else
            {
                // The game adds the sun after the shadow test, outside the
                // generic local-light rolloff and metallic diffuse attenuation.
                float glint = MicroGlint(worldPos,normal,viewDir,sunDirection,hit.family,hit.flakes);
                float baseEnergy = CoatTransmission(hit,normal,viewDir,sunDirection);
                float3 coat = ClearcoatLobe(hit,viewDir,sunDirection);
                if (nativePaint)
                {
                    float3 base = albedo*saturate(nl*paintCurve.x+paintCurve.y) +
                        PaintSunHighlight(normal,viewDir,hitRoughness,hit.specular) + glint;
                    float3 pSun = sunLight * (base*baseEnergy + coat);
                    separateLight += pSun;
                }
                else
                {
                    float cosine = nativeWorld ? saturate(nl*paintCurve.x+paintCurve.y) : max(nl,0.0);
                    float3 sDiff = albedo * sunLight * (cosine*baseEnergy);
                    if (hit.family & 1u)
                        sDiff += SkinSubsurface(normal, viewDir, sunDirection, sunLight, albedo);
                    float3 sSpec = sunLight * (baseEnergy*(GgxHighlight(normal,viewDir,sunDirection,f0,hitRoughness) + glint) + coat);
                    diffuse += sDiff;
                    highlight += sSpec;
                }
            }
#endif
        }
        else if (visible)
        {
            if (skin)
                diffuse += SkinSubsurface(normal,viewDir,sunDirection,sunColor*sunIntensity,albedo);
            else
            {
                float fwd = pow(saturate(dot(-viewDir,sunDirection)),3.0);
                float3 leafTint = sqrt(saturate(albedo))*albedo;
                float thickness = rcp(max(0.18,-nl));
                float3 transmission = leafTint*exp(-thickness*float3(0.38,0.19,0.48));
                diffuse += transmission*sunColor*sunIntensity*((-nl)*0.45+fwd*0.55);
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
    uint chosen = 0xffffffffu;
#endif

#ifdef DXR_DIRECT_TRACE
    LightIterator iter = BeginLights(worldPos);
#else
    LightIterator iter;
    if (probePass) iter = BeginLights(worldPos);
    else iter = BeginSurfaceLights(worldPos);
#endif
    uint i;
    [loop] while (NextLight(iter,i))
    {
        const LocalLight light = lights[i];
        const float3 toLight = light.position - worldPos;
        const float distSq = dot(toLight, toLight);
        const float x = distSq * light.inverseRadius * light.inverseRadius;
        if (x >= 1.0 || distSq <= 0.04) continue;

        if (x >= LightRangeSquared(light.flags,true,(passOptions.w & QuarticLights) != 0u)) continue;
        const float invDist = rsqrt(distSq);
        const float3 dir = toLight * invDist;
        const float falloff = 1.0 - x;
        if (light.flags & LightFlagFill)
        {
            const float litFill = FillPower(light,falloff,dot(normal,dir),dir);
            diffuse += albedo * light.color * litFill;
            continue;
        }
        const float attenDist = RangeAttenuation(light, falloff);
        if (attenDist <= 0.0) continue;

        const float atten = DirectAttenuation(light, normal, dir, attenDist) *
            DirectVisibilityWeight(light.pad.x,hit.ambientLoss);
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
            [unroll] for (uint k = lastRank; k > 0u; --k)
            {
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
            if (!RankedLampVisible(score)) continue;
            reservoirTotal += score;
            if (Random(state) * reservoirTotal < score)
                chosen = idx;
        }
#endif
    }

#ifndef DXR_COMPACT_TRACE
    // The reservoir sample follows the four exact ranks. Keep its original
    // roughness, reach and estimator weight, sharing the material and shadow code.
    // Diffuse GI bounces already trace emission directly in ShadeLighting.
    const bool diffuseOnly = !reflection && !storefront;
    float3 emitter = 0.0;
#ifndef DXR_NRD_DIFFUSE
    if (!diffuseOnly && (flags & FlagEmissive) && (flags & FlagHasEmissive))
    {
        float unused;
        emitter = albedo * SampleEmitter(worldPos+lift,normal,0.0,state,unused,false);
    }
#endif
    const bool tail = chosen != 0xffffffffu;
    float secondShadow = 0.0;
    [branch] if (options.facadeWeight > 0.0)
        secondShadow = SecondFacadeShadow(options.facadeWeight,bestScore.y,bestScore.z,budgetPressure);
    [loop]
    for (uint rank = 0; rank < (tail ? 5u : 4u); ++rank)
    {
        const bool sampled = rank == 4u;
        uint slot = min(rank,3u);
        // A selected tail implies all four higher ranks passed the cutoff.
        if (!RankedLampVisible(bestScore[slot])) break;
        const LocalLight light = lights[sampled ? chosen : best[slot]];
        const float3 toLight = light.position - worldPos;
        const float dist = length(toLight);
        float3 rad = light.color * (sampled ? SampledLampScale(reservoirTotal,RadiancePeak(light.color)) : bestAtten[slot]);
        const bool traceShadow = diffuseOnly
            ? (rank == 0u && hit.t < 20.0)
            : ((rank == 0u && hit.t < 50.0) || (sampled && hit.t < 35.0) || (rank == 1u && secondShadow > 0.0));
        if (traceShadow)
        {
            float3 shadowOrigin = worldPos + lift;
            float3 toSample = sampled ? toLight-lift : light.position-shadowOrigin;
            const float sampleDist = length(toSample);
            float3 shadowDir = toSample / max(sampleDist,1e-5);
            float limit = ShadowReach(sampleDist,0.35);
            if (SecondaryShadow(shadowOrigin,shadowDir,limit,1u,probePass,shadowMin))
            {
                if (rank != 1u || secondShadow >= 1.0) continue;
                rad *= 1.0 - secondShadow;
            }
#ifndef DXR_NRD_DIFFUSE
            if (!diffuseOnly && rank == 0u && hit.t < LampTintLimit && sampleDist > 0.4 && hitRoughness < 0.35 && budgetPressure < 0.5)
                rad *= LightTransmission(shadowOrigin,shadowDir,shadowMin,limit,LightingDetailWeight(hit.t,LampTintLimit));
#endif
        }
        const float3 lDir = toLight / max(dist, 1e-4);
#ifdef DXR_NRD_DIFFUSE
        diffuse += albedo * rad * TerminatorWeight(hit, lDir);
#else
        if (diffuseOnly)
            diffuse += albedo * rad * TerminatorWeight(hit, lDir);
        else
        {
            float roughness = sampled ? hitRoughness : saturate(hitRoughness + LampRadius(light) / max(2.0 * dist, 0.5));
            ShadeLocalMaterial(hit,worldPos,viewDir,lDir,rad,f0,roughness,diffuse,highlight);
        }
#endif
    }
    diffuse += emitter;
#endif

    if (areaCount && (flags & FlagEmissive))
    {
        uint areaSeed = Hash(asuint(worldPos.x) ^ Hash(asuint(worldPos.y)) ^ asuint(worldPos.z) ^ frame);
        diffuse += albedo * EditedLight(worldPos+lift,normal,areaSeed,shadowMin);
    }

#ifdef DXR_NRD_DIFFUSE
    return max(diffuse * (1.0 - f0) * (1.0 - hit.metallic), 0.0);
#else
    if (!reflection && !storefront)
        return max(diffuse * (1.0 - f0) * (1.0 - hit.metallic), 0.0);

    // Hue-preserving specular rolloff (FEAR 6ed9d59 / 0605663)
    float specScale = 0.15 / (1.0 + RadiancePeak(highlight) * 0.18);
    highlight *= specScale;
    const float3 ibl = SurfaceSkySpecular(normal,viewDir,hitRoughness,f0);
    return max(diffuse * (1.0 - f0) * (1.0 - hit.metallic) + highlight + ibl + separateLight, 0.0);
#endif
}
