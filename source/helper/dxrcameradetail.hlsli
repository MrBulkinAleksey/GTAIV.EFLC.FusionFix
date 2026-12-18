// Primary optical properties are resolved before packing. Keep the
// geometric face, owner and motion separate from the wet shading normal.
bool PuddleReceiver(HitInfo hit)
{
    return !hit.dry && wetness > 0.05 && hit.worldNormal.z > 0.90 && hit.staticBuilding &&
        !hit.foliage && hit.metallic < 0.25 && interiorFactor < 0.35;
}

float ApplyPuddle(inout HitInfo hit, float3 pos)
{
    float puddleMask = 0.0;
    if (PuddleReceiver(hit))
    {
        float2 wp = pos.xy * 0.19;
        float n1 = sin(wp.x * 1.7 + cos(wp.y * 1.3)) * 0.5 + 0.5;
        float n2 = sin((wp.x * 2.9 - wp.y * 2.3) * 1.3) * 0.5 + 0.5;
        float n3 = cos((wp.x * 0.8 + wp.y * 1.1) * 3.7) * 0.5 + 0.5;
        float hMask = n1 * 0.5 + n2 * 0.3 + n3 * 0.2;
        puddleMask = smoothstep(0.62 - wetness * 0.34, 0.76 - wetness * 0.28, hMask) * saturate(wetness * 1.25);
        if (puddleMask > 0.01)
        {
            hit.albedo *= lerp(1.0, 0.58, puddleMask);
            hit.roughness = lerp(hit.roughness, 0.035, puddleMask);
            hit.specular = max(hit.specular, lerp(hit.specular, 0.045, puddleMask));
            float3 flatN = float3(0.0, 0.0, 1.0);
            if (surfaceWetness.w > 0.25 && hit.t < 28.0)
            {
                float2 cell = floor(pos.xy * 1.8);
                float2 loc = frac(pos.xy * 1.8) - 0.5;
                float hCell = frac(sin(dot(cell, float2(127.1, 311.7))) * 43758.5453);
                float tR = frac(waterTime * 1.32 + hCell);
                float dR = length(loc);
                float ring = sin((dR - tR * 0.48) * 42.0) * exp(-abs(dR - tR * 0.48) * 18.0) * (1.0 - tR);
                float2 rGrad = (loc / max(dR, 0.01)) * ring * (0.045 * saturate(surfaceWetness.w) * (1.0 - smoothstep(14.0, 28.0, hit.t)));
                flatN = normalize(float3(rGrad.x, rGrad.y, 1.0));
            }
            hit.worldNormal = normalize(lerp(hit.worldNormal, flatN, puddleMask * 0.92));
        }
    }
    return puddleMask;
}

void ApplyMicroDetail(inout HitInfo hit, float3 pos, float puddleMask)
{
    if (!hit.dynamic && !hit.foliage && hit.roughness > 0.2 && hit.t < 20.0 && hit.metallic < 0.25 && puddleMask < 0.5)
    {
        float fade = (1.0 - smoothstep(10.0, 20.0, hit.t)) * (1.0 - puddleMask);
        float3 p3 = pos * 14.0;
        float g1 = sin(p3.x) * cos(p3.y) * sin(p3.z + p3.x * 0.5);
        float g2 = cos(p3.x * 2.3 - p3.z * 1.9) * sin(p3.y * 2.1 + p3.x * 1.7);
        float3 microGrad = float3(g1, g2, g1 - g2) * (0.042 * fade);
        hit.worldNormal = normalize(hit.worldNormal + microGrad - hit.worldNormal * dot(hit.worldNormal, microGrad));
        hit.roughness = saturate(hit.roughness + (g1 * 0.5 + g2 * 0.5) * 0.075 * fade);
    }
}

float3 WindowInterior(HitInfo hit, float3 pos, float3 direction)
{
    if (hit.staticBuilding && !hit.dynamic && !hit.foliage && hit.roughness < 0.25 && nightEmission > 0.12 &&
        abs(hit.worldNormal.z) < 0.35 && hit.t < 180.0 && RadiancePeak(hit.albedo) > 0.25)
    {
        float3 roomScale = float3(3.6, 3.6, 3.2);
        float3 rPos = pos / roomScale;
        float3 rCell = floor(rPos);
        float3 rFrac = frac(rPos);
        float3 rDir = direction / roomScale;
        // Divide the distance to the forward wall by the speed along
        // each axis. A tiny negative component still faces the lower wall.
        float3 tMax = abs(step(0.0, rDir) - rFrac) / max(abs(rDir),1e-4);
        float tRoom = min(tMax.x, min(tMax.y, tMax.z));
        float3 hitR = saturate(rFrac + rDir * max(tRoom, 0.0));
        float roomHash = frac(sin(dot(rCell, float3(12.9898, 78.233, 37.719))) * 43758.5453);
        float3 roomTint = lerp(float3(1.05, 0.86, 0.62), float3(0.76, 0.88, 1.08), step(0.68, roomHash));
        float ceilGlow = smoothstep(0.65, 0.98, hitR.z) * 1.35 + 0.35;
        float wallShade = lerp(0.45, 1.0, 1.0 - abs(hitR.z - 0.5) * 0.8);
        float depthAtten = exp(-max(tRoom, 0.0) * 0.55);
        float winFade = (1.0 - smoothstep(110.0, 180.0, hit.t)) * saturate(nightEmission * 1.5);
        return hit.albedo * roomTint * (ceilGlow * wallShade * depthAtten * 0.55 * winFade);
    }
    return 0.0;
}
