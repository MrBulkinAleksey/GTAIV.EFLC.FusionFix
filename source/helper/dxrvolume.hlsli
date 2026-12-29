// Front-to-back atmospheric scattering. A column has 32 quadratic distance
// intervals and a clear boundary at the eye. All lights share the scene grid.
[numthreads(8,8,1)]
void IntegrateFog(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= 160u || id.y >= 90u) return;
    bool valid;
    const float3 view = ViewRay((float2(id.xy) + 0.5) / float2(160,90),valid);
    const float3 dir = valid ? normalize(view) : float3(0,0,1);
    float4 integral = float4(0,0,0,1);
    fogOutput[uint3(id.xy,0u)] = integral;
    uint sunHint = 0u, lampHint = 0u, coveredThrough = 0u;
    float lastVisibility = -1.0;
    const float sunLimit = min(maxRayDistance, 80.0);
    const float3 sunlight = sunColor * sunIntensity * FogSunPhase(dot(dir,sunDirection));
    uint seed = Hash(1u + id.x + id.y * 160u + frame * 0x9e3779b9u);
    float start = 0.0;
    const uint slices = fogSlices;
    const bool allowChecker = fogCache && !(qualityFlags & DisableSparseSampling);
    [loop]
    for (uint k = 1u; k <= slices; ++k)
    {
        const float endDistance = 96.0 * float(k*k) / float(slices*slices);
        const float3 p = EyePosition() + dir * (0.5 * (start + endDistance));
        const float2 weights = AirWeights(p,endDistance - start);
        // Temporal 3D checkerboard reuse: on alternating froxels, reuse valid previous
        // sun visibility and lamp irradiance directly without tracing any shadow rays.
        bool reusedCell = false;
        uint4 reusedHistory = 0u;
        if (allowChecker && (((id.x ^ id.y ^ k ^ frame) & 1u) != 0u))
        {
            uint3 prevCell;
            uint prevId;
            if (ReadFogHistory(p, prevCell, reusedHistory) &&
                !(reusedHistory.z & FogFlashBit) &&
                ReusableFogIncident(reusedHistory.z, prevId))
            {
                reusedCell = true;
            }
        }
        float visibility = 0.0;
        float3 lamp = 0.0;
        if (reusedCell)
        {
            const float4 oldVal = FogIncident(reusedHistory);
            visibility = sunIntensity > 0.0 ? saturate(oldVal.a) : 0.0;
            lastVisibility = visibility;
            lamp = oldVal.rgb;
            fogCells[FogAddress(id.xy,k-1u)] = reusedHistory;
            lamp *= FogLocalPhase(dir, reusedHistory.w >> 16u);
        }
        else
        {
            if (sunIntensity > 0.0)
            {
                // Beyond half-range (24+ m), alternate slices reuse previous slice sun visibility.
                if (k > (slices >> 1u) && ((k & 1u) == 0u) && lastVisibility >= 0.0)
                    visibility = lastVisibility;
                else
                    visibility = FogSunBlocked(p,dir,sunLimit,k,slices,sunHint,coveredThrough) ? 0.0 : 1.0;
                // Refine a shaft boundary inside the entering half of this
                // interval (near range only). Keep the centre test for detecting the next edge.
                float centreVisibility = visibility;
                if (!(qualityFlags & DisableVolumeRefinements) && lastVisibility >= 0.0 && visibility != lastVisibility &&
                    endDistance <= 24.0 && endDistance-start > 0.6 && budgetPressure < 0.6 && weights.y > 0.0)
                {
                    float3 early = p - dir*(0.25*(endDistance-start));
                    float earlyVisibility = TraceShadowAny(early,sunDirection,sunLimit) ? 0.0 : 1.0;
                    visibility = lerp(visibility,earlyVisibility,0.375);
                }
                lastVisibility = centreVisibility;
            }
            if (fogCache)
            {
                uint2 meta;
                uint4 history;
                bool hasHistory;
                float3 scattered;
                lamp = SampleFogLights(p,k,seed,lampHint,meta,history,hasHistory,scattered);
                if (!(meta.x & FogFlashBit)) lamp += scattered;
                lamp += FogSign(p,seed);
                if (probeHistory && endDistance < 32.0)
                    lamp += 0.08 * (1.0 - smoothstep(20.0,32.0,endDistance)) * CachedBounce(p,-dir);
                // A sign can light a cell without an ordinary lamp reservoir.
                // Empty cells and flash-only cells never consume history.
                if (meta.x == 0u && any(lamp > 0.0))
                {
                    uint3 cell;
                    uint unused;
                    if (ReadFogHistory(p,cell,history))
                        hasHistory = ReusableFogIncident(history.z,unused);
                }
                if (hasHistory && !(meta.x & FogFlashBit) && any(lamp > 0.0))
                {
                    float3 old = FogIncident(history).rgb;
                    float change = abs(RadiancePeak(lamp)-RadiancePeak(old)) / max(0.02,RadiancePeak(lamp));
                    lamp = lerp(lamp,old,0.75 * (1.0 - smoothstep(0.15,0.65,change)));
                }
                fogCells[FogAddress(id.xy,k-1u)] = uint4(PackFogIncident(lamp,visibility),meta);
                lamp *= FogLocalPhase(dir,meta.y >> 16u);
            }
            else lamp = FogLamp(p,lampHint,true,k);
        }
        float3 sun = 0.0;
        if (visibility > 0.0) sun = sunlight * (visibility * FogSunTransmission(p));
        float3 scatter = ambientColor * ambientScale + lamp + sun;
        integral.rgb += integral.a * (weights.x * LimitRadiance(scatter, 4.0) + BeamScatter(lamp,sun,weights.y));
        integral.a *= 1.0 - weights.x;
        fogOutput[uint3(id.xy,k)] = integral;
        start = endDistance;
    }
    // Guard the last active slice against interpolation into old data.
    if (slices < 32u) fogOutput[uint3(id.xy,slices+1u)] = integral;
}

float4 FogAt(uint2 pixel, float distanceToEye)
{
    // IntegrateFog builds an unjittered view grid. Look up the same ray
    // that supplied the receiver depth, including the raster origin.
    const float2 uv = UnjitteredUV(float2(pixel) + 0.5);
    const float2 xy = clamp(uv * float2(160,90) - 0.5, 0.0, float2(159,89));
    const uint slices = fogSlices;
    const float z = sqrt(saturate(distanceToEye / 96.0)) * float(slices);
    return fogVolume.SampleLevel(linearClamp,(float3(xy,z)+0.5)/float3(160,90,33),0.0);
}
