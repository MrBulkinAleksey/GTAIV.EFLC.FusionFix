// Scaling all channels together keeps the same hue as a direct diffuse
// connection to this source.
float3 ScreenRadiance(float3 sampleColor)
{
    return LimitRadiance(clamp(sampleColor,0.0,65504.0),ScreenRadianceLimit);
}

static const uint ScreenFilterDefault = 0u;
static const uint ScreenFilterPaint = 1u;
static const uint ScreenFilterDiffuse = 2u;
static const uint ScreenFilterWorld = 3u;

float3 ScreenTap(float3 colour, uint filterMode, bool subpixel = false)
{
    // SampleHistory clamps after linear filtering. Keep the FP16 range
    // until the depth-tested weights resolve.
    if (filterMode == ScreenFilterWorld)
        return clamp(colour,0.0,subpixel ? 65504.0 : ScreenRadianceLimit);
    return ScreenRadiance(colour);
}

float ScreenDistanceAt(int2 pixel, out bool valid)
{
    const float4 pointH = ScenePointAt(pixel,valid);
    return valid ? length(pointH.xyz) / abs(pointH.w) : 0.0;
}

bool ScreenLightAt(float3 worldPos, float3 eye, float spread, bool storefront, bool ticker,
    out float3 light, out float confidence, uint filterMode = ScreenFilterDefault, float minimumConfidence = 0.0)
{
    const bool paintHit = filterMode == ScreenFilterPaint;
    light = 0.0;
    confidence = 0.0;
    if (!ticker && storefront && (flags & FlagHasGlassSceneColor) == 0u) return false;
    // Only XY and W are needed for perspective projection. Omit the view translation.
    const float3 relativeHit = worldPos - eye;
    const float4 clip = mul(worldToClip, float4(relativeHit, 0.0));
    if (clip.w <= 0.01) return false;
    const float2 ndc = clip.xy / clip.w;
    if (any(abs(ndc) >= 1.0)) return false;
    const float2 pixelF = (ndc * float2(0.5, -0.5) + 0.5) * float2(renderSize) + jitter;
    const int2 pixel = int2(floor(pixelF));
    if (any(pixel < 0) || any(pixel >= int2(renderSize))) return false;

    bool valid;
    const float seenDistance = ScreenDistanceAt(pixel, valid);
    if (!valid) return false;
    const float expected = length(relativeHit);
    const float mismatch = abs(seenDistance - expected);
    // A pane or the far side of the door can sit inside the usual
    // tolerance. Reject a different material before borrowing its shadows.
    if (paintHit && (uint(materialId[pixel] * 255.0 + 0.5) & 7u) != 2u) return false;
    const float tolerance = paintHit ? max(0.045,0.006*expected) : max(0.15, 0.025 * expected);
    if (mismatch > tolerance) return false;

    const float edge = 1.0 - max(abs(ndc.x), abs(ndc.y));
    // A reflected pavement hit can cover many screen pixels per step
    // along the pane. Give shallow hits more room to leave the image.
    const float edgeWidth = filterMode == ScreenFilterWorld ? clamp(0.6/clip.w,0.04,0.20) : (storefront ? 0.06 : 0.04);
    confidence = (1.0 - smoothstep(tolerance * 0.5, tolerance, mismatch)) * smoothstep(0.0, edgeWidth, edge);
    // A diffuse extension without a probe fallback discards unreliable
    // hits. Reject them before loading and filtering the HDR neighbourhood.
    [branch] if (minimumConfidence > 0.0 && confidence < minimumConfidence) return false;
    // History may lack the late ticker replay. Use the current HDR
    // image only on the depth-tested backing. Do not cache moving letters or
    // smear their one-pixel strokes with the normal rough-surface prefilter.
    if (ticker)
    {
        light = clamp(sceneColor[pixel].rgb, 0.0, 16.0);
        return true;
    }
    // A perfectly sharp pane still needs the same HDR response as a
    // subpixel blur. PaneNeighbourWeight already excludes its outer taps.
    const bool subpixel = !storefront && spread <= 0.002;
    light = ScreenTap(secondaryColor[pixel].rgb,filterMode,subpixel);
    // Resolve subpixel hits on polished paint and the windscreen bounce
    // around texel centres. Reject neighbours on a different depth layer.
    [branch] if (subpixel)
    {
        const float2 offset = frac(pixelF) - 0.5;
        const int2 stepDir = int2(sign(offset));
        const float2 f = abs(offset);
        const float layerTolerance = max(0.03, expected * 0.005);
        const float layerNear = max(0.0,seenDistance - layerTolerance);
        const float layerFar = seenDistance + layerTolerance;
        const float2 bounds = float2(layerNear * layerNear,layerFar * layerFar);
        float weight = (1.0 - f.x) * (1.0 - f.y);
        float3 sum = light * weight;
        [unroll] for (int i = 1; i <= 3; ++i)
        {
            const int2 side = int2(i & 1, i >> 1);
            const float2 w = lerp(1.0 - f, f, float2(side));
            const float tapWeight = w.x * w.y;
            if (tapWeight <= 0.0) continue;
            const int2 tap = pixel + side * stepDir;
            if (any(tap < 0) || any(tap >= int2(renderSize))) continue;
            if (paintHit && (uint(materialId[tap] * 255.0 + 0.5) & 7u) != 2u) continue;
            bool tapValid;
            const float4 other = ScenePointAt(tap,tapValid);
            if (!tapValid || !ScreenLayerMatches(dot(other.xyz,other.xyz),other.w,bounds.x,bounds.y)) continue;
            sum += ScreenTap(secondaryColor[tap].rgb,filterMode,true) * tapWeight;
            weight += tapWeight;
        }
        light = sum / weight;
        if (filterMode == ScreenFilterWorld) light = min(light,ScreenRadianceLimit);
        return true;
    }
    const float projectedRadius = spread * length(worldToClip[1].xyz) * float(renderSize.y) / clip.w;
    const float neighbourWeight = storefront ? PaneNeighbourWeight(projectedRadius) : 1.0;
    [branch]
    if (neighbourWeight > 0.0)
    {
        // Offsets smaller than one pixel can fetch the centre again.
        // Keep its weight fixed as the first ring comes into focus.
        const float radius = clamp(projectedRadius,1.0,8.0);
        float3 sum = light * 2.0;
        float weight = 2.0;
        const float centreSq = dot(light,light);
        const float depthTolerance = max(0.15, 0.02 * expected);
        // Pixel centres are half-integers. Use the same containing texel as
        // the centre tap so horizontal offsets never change the sample row.
        [unroll]
        for (int i = 0; i < 4; ++i)
        {
            const float2 axis = i < 2 ? float2(1.0, 0.0) : float2(0.0, 1.0);
            const int2 tap = int2(floor(pixelF + axis * ((i & 1) ? -radius : radius)));
            if (any(tap < 0) || any(tap >= int2(renderSize))) continue;
            bool tapValid;
            const float tapDistance = ScreenDistanceAt(tap, tapValid);
            if (!tapValid) continue;
            float w = neighbourWeight * saturate(1.0 - abs(tapDistance - expected) / depthTolerance);
            if (w <= 0.0) continue;
            // A thin coloured source and its backing can share the same
            // depth. Use the existing HDR taps to keep their bounces distinct.
            const float3 colour = ScreenTap(secondaryColor[tap].rgb,filterMode);
            if (filterMode == ScreenFilterDiffuse)
                w *= GiChromaWeight(centreSq,dot(colour,colour),dot(light,colour));
            sum += colour * w;
            weight += w;
        }
        light = sum / weight;
    }
    return true;
}

uint LightingStamp(float3 position, out bool inGrid)
{
    const LightIterator grid = LocateLights(position);
    const uint i = grid.cellBase / 2u;
    inGrid = grid.inGrid;
    return cacheEpoch ^ (inGrid ? (cellKeys[i / 4u][i & 3u] & 0x7fffffffu) : 0u);
}

uint LightingStamp(float3 position)
{
    bool inGrid;
    return LightingStamp(position,inGrid);
}

// A column carries up to eight emissive dots. The producer selects
// the number of rows and whether nearby walls may serve as a backing.
bool TickerAt(float3 hitPos, float3 viewDir, bool backing, float3 n, out float intensity)
{
    intensity = 0.0;
    const int2 tile = int2(floor((hitPos.xy - gridOrigin.xy) / 24.0));
    uint3 runs = ~0u;
    if (all(tile >= 0) && all(tile < 16))
        runs = tickerCells[tile.y * 16 + tile.x].xyz;
    else if (!backing)
        return false;
    [loop]
    while (any(runs))
    {
        const uint word = runs.x ? 0u : (runs.y ? 1u : 2u);
        const uint i = word * 32u + firstbitlow(runs[word]);
        runs[word] &= runs[word] - 1u;
        if (i >= min(tickerInfo.x, 96u)) break;
        const TickerRun run = tickerRuns[i];
        if (!(run.pitch > 0.0)) continue;
        const float3 relative = hitPos - run.origin;
        const uint columns = run.range >> 16;
        const float2 axis = run.columnStep.xy;
        const float2 normal = float2(-axis.y, axis.x);
        const float facing = dot(viewDir.xy, normal);
        if (abs(facing) < 1e-5) continue;
        const float t = -dot(relative.xy, normal) / facing;
        // Some marquees are part of the building atlas. Require a close,
        // parallel wall before replacing a small patch of an untagged facade.
        if (!backing)
        {
            if (abs(t) > clamp(3.0 * run.pitch, 0.15, 0.5)) continue;
            if (abs(dot(n.xy, normal)) < 0.85 * length(normal)) continue;
        }
        else if (abs(t) > max(0.5, 3.0 * run.pitch)) continue;
        const float3 local = relative + t * viewDir;
        const float u = dot(local.xy, axis) / dot(axis, axis);
        const float v = (u * run.columnStep.z - local.z) / run.pitch;
        const int2 cell = int2(floor(float2(u, v) + 0.5));
        int rows = (tickerInfo.w & 128u) ? int((tickerInfo.w>>4u)&7u)+1 : 8;
        if (cell.x < 0 || cell.x >= int(columns) || cell.y < 0 || cell.y >= rows) continue;
        const uint col = (run.range & 65535u) + uint(cell.x);
        if (col >= min(tickerInfo.y, 4096u)) continue;
        const uint bits = tickerMasks[col >> 4][(col >> 2) & 3u];
        if ((bits >> ((col & 3u) * 8u + uint(cell.y))) & 1u)
        {
            const float2 d = float2(u, v) - float2(cell);
            intensity = exp2(-12.0 * dot(d, d));
        }
        return true;
    }
    return false;
}

bool ShadeTicker(HitInfo hit, float3 hitPos, float3 viewDir, out float3 colour)
{
    colour = 0.0;
    bool project = hit.staticBuilding && (tickerInfo.w & 8u);
    if ((!hit.ticker && !project) || !tickerInfo.x) return false;
    float intensity;
    if (!TickerAt(hitPos, viewDir, hit.ticker, hit.worldNormal, intensity)) return false;
    uint rgb = tickerInfo.w>>8u;
    float3 radiance = (tickerInfo.w & 128u) ? float3(rgb&255u,(rgb>>8u)&255u,rgb>>16u)/24.0 : 1.0;
    colour = hit.albedo * ambientColor * ambientScale + radiance * intensity;
    return true;
}

float3 CacheAlbedo(float3 albedo)
{
    return max(albedo,0.12);
}

float3 RestoreCachedLight(float3 irradiance, float3 albedo, bool world)
{
    // A brighter texel in the same cell can amplify a bounded sample.
    // Restore the world limit before blending with another estimate.
    const float3 light = irradiance * CacheAlbedo(albedo);
    return world ? min(light,ScreenRadianceLimit) : light;
}

float3 ShadeHit(inout HitInfo hit, float3 hitPos, float3 eye, float3 viewDir, float spread, bool storefront,
    out float confidence, float screenCacheWeight = 1.0, bool reflection = false, float facadeStrength = 0.0)
{
#ifndef DXR_COMPACT_TRACE
    float3 tickerColour;
    [branch]
    if (ShadeTicker(hit, hitPos, viewDir, tickerColour))
    {
        hit.dynamic = true;
        hit.ticker = true;
        confidence = 1.0;
        return tickerColour;
    }
#endif
    const bool road = (hit.family & MetaPavement) != 0u;
    const float3 gridPos = hitPos * (road ? 4.0 : 2.0);
    float3 screenLight = 0.0;
    confidence = 0.0;
    bool onScreen = false;
    const bool world = reflection && WorldReflectionSurface(hit.family,hit.staticBuilding,hit.dynamic,hit.customPbr);
    const uint surfaceSlot = hit.slot ^ ScreenLightSalt(road,world);
    // Opposite faces of a pillar, vehicle or character can pass the same depth
    // tolerance. Only a surface facing the camera can borrow its screen light.
    const float facing = dot(RayFace(hit), eye - hitPos);
    const bool building = reflection && ReflectedBuilding(world,hit.staticBuilding,hit.dynamic,hit.foliage,hit.customPbr);
    const float screenWeight = building && facadeStrength > 0.0 ? FacadeScreenWeight(facadeStrength,hit.t) : 1.0;
    if ((world || building) && screenWeight > 0.0)
        screenCacheWeight = min(screenCacheWeight,ReflectedWorldCacheWeight(hit.t,facing,world));
    screenCacheWeight = min(screenCacheWeight,screenWeight);
    if (!hit.customPbr && facing > 0.0 && screenWeight > 0.0)
    {
        const bool paintHit = !(qualityFlags & DisablePaintGlassSky) && reflection && (hit.family & 2048u) && !storefront;
        onScreen = ScreenLightAt(hitPos, eye, paintHit ? min(spread,0.002) : spread,
            storefront, hit.ticker, screenLight, confidence,
            paintHit ? ScreenFilterPaint : world ? ScreenFilterWorld : (reflection ? ScreenFilterDefault : ScreenFilterDiffuse));
        confidence *= screenWeight;
    }
    if (onScreen && confidence >= 1.0)
    {
        // Cache approximate irradiance on static surfaces. Restore local texture detail at lookup.
        // Key by cacheEpoch rather than per-cell movingKeys so passing traffic does not orphan
        // every static surface in a 24 m cell; short per-entry lifetimes handle local light changes.
        if (!storefront && !hit.dynamic && screenCacheWeight > 0.0)
        {
            const int3 cell = int3(round(gridPos));
            StoreRadiance(RadianceKey(cell, surfaceSlot ^ cacheEpoch, hit.worldNormal, hit.frontFace), screenLight / CacheAlbedo(hit.albedo));
        }
        return screenLight;
    }

    // Use the same fallback on both sides of the raster edge. Only the
    // uncovered fraction can borrow cached illumination. Never publish a blend.
    float3 cachedLight = onScreen ? screenLight : 0.0;
    float cacheBlend = onScreen ? confidence : 0.0;
    // All off-screen caches use the same epoch-keyed static stamp so traffic movement
    // does not orphan the hash table every frame.
    const bool screenCache = !hit.customPbr && !hit.dynamic && screenCacheWeight > 0.0;
    // Keep nearest-cell 0.5 m distantCache active unconditionally for diffuse GI (NRD-denoised),
    // but only under adaptive/budget pressure for reflections so glossy building reflections
    // never show popping 0.5 m cache squares.
    const bool distantCache = !onScreen && !hit.dynamic &&
        ((!reflection && !storefront && hit.t > 2.0) ||
         (reflection && ((flags & FlagAdaptive) || budgetPressure > 0.0) &&
          hit.t > (storefront ? 35.0 : 25.0) && hit.roughness > 0.40));
    bool inGrid = false;
    uint lightingStamp = cacheEpoch;
    if (distantCache) LightingStamp(hitPos, inGrid);
    if (screenCache)
    {
        float3 cachedSum = 0.0;
        float cachedWeight = 0.0;
        const uint lifetime = road ? 8u : 45u;
        if (!reflection)
        {
            // Diffuse GI bounces are denoised by NRD, so a single nearest-cell
            // lookup saves 3/4 of global radianceCache reads without visible seams.
            const int3 cell = int3(round(gridPos));
            const uint key = RadianceKey(cell, surfaceSlot ^ lightingStamp, hit.worldNormal, hit.frontFace);
            float3 cached;
            uint age;
            if (ReadRadiance(Hash(key), cached, lifetime, age))
            {
                const float trust = ScreenCacheTrust(age,lifetime,hit.roughness);
                if ((flags & FlagProfile) && trust < 1.0) CountEvent(94);
                cachedSum = cached * trust;
                cachedWeight = trust;
            }
        }
        else
        {
            // Tetrahedral interpolation is continuous across cell faces with
            // four lookups. Sort the fractional coordinates, breaking ties XYZ.
            const int3 cell = int3(floor(gridPos));
            // Stepping an axis toggles only its contribution to the hash.
            // Derive all four keys from three multiplies and one surface tag.
            uint3 xyz = asuint(cell) * RadiancePrimes;
            uint3 stride = xyz ^ (xyz + RadiancePrimes);
            const float4 weights = TetrahedralWeights(frac(gridPos),stride);
            uint base = xyz.x ^ xyz.y ^ xyz.z ^ RadianceSurface(surfaceSlot ^ lightingStamp, hit.worldNormal, hit.frontFace);
            uint4 keys = base ^ uint4(0u,stride.x,stride.x ^ stride.y,stride.x ^ stride.y ^ stride.z);
            [unroll]
            for (int i = 0; i < 4; ++i)
            {
                if (weights[i] == 0.0) continue;
                float3 cached;
                uint age;
                if (ReadRadiance(Hash(keys[i]), cached, lifetime, age))
                {
                    const float trust = ScreenCacheTrust(age,lifetime,hit.roughness);
                    if ((flags & FlagProfile) && trust < 1.0) CountEvent(94);
                    const float weight = weights[i] * trust;
                    cachedSum += cached * weight;
                    cachedWeight += weight;
                }
            }
        }
        if (cachedWeight > 0.0)
        {
            const float3 restored = RestoreCachedLight(cachedSum / cachedWeight,hit.albedo,world);
            const float share = (1.0-cacheBlend) * screenCacheWeight * smoothstep(0.05,0.50,cachedWeight);
            if (share > 0.0)
            {
                if (onScreen) CountEvent(95);
                cachedLight = lerp(cachedLight,restored,share/(cacheBlend+share));
                cacheBlend += share;
            }
            if (cacheBlend >= 1.0) return cachedLight;
        }
    }

    // Both local caches must distinguish the lighting model used below.
    const uint rebuiltStamp = lightingStamp ^ RebuiltLightSalt(reflection,storefront);
    uint writeMode = 0u, writeKey = 0u;
    // A separate 2 MiB region stores irradiance on matte static triangles.
    // Quantized view and normal bins limit changes in the weak specular term.
    // Both words carry the tag so competing writers cannot refresh a stale key.
#ifndef DXR_COMPACT_TRACE
    if (!onScreen && screenCache && !(qualityFlags & DisableTriangleCache) && hit.staticBuilding && !hit.foliage &&
        !hit.ticker && hit.t > 2.0 &&
        hit.roughness >= 0.48 && hit.metallic < 0.05 && hit.specular <= 0.08 &&
        !areaCount && !debugView && screenCacheWeight >= 1.0 && cacheBlend < 0.05)
    {
        CountEvent(53);
        uint material = Hash(hit.triangleKey ^ Hash(hit.slot) ^ Hash(hit.diffuseSlot));
        uint salt = material ^ rebuiltStamp ^ RadianceSurface(hit.family,viewDir,hit.frontFace);
        uint key = RadianceKey(int3(floor(hitPos * (road ? 8.0 : 4.0))),salt,hit.worldNormal,hit.frontFace);
        uint2 at = uint2((key & 1023u)*2u,1024u+((key >> 10u) & 255u));
        uint tag = key >> 18u;
        uint packed = radianceCache[at];
        uint stamp = radianceCache[at+uint2(1,0)];
        if ((flags & FlagHistoryValid) && ValidRadiance(packed,stamp,tag,RadianceTime(frame),road ? 3u : 10u))
        {
            CountEvent(54);
            return lerp(RestoreCachedLight(DecodeRadiance(packed),hit.albedo,world),cachedLight,cacheBlend);
        }
        writeMode = 2u;
        writeKey = key;
    }
#endif
    // Short-lived off-screen lighting includes visibility of the sun and brightest
    // local light. Keep it separate from the long-lived screen-derived irradiance.
    if (distantCache && !writeMode && inGrid)
    {
        const uint key = RadianceKey(int3(round(hitPos * 2.0)), hit.slot ^ rebuiltStamp, hit.worldNormal, hit.frontFace);
        float3 cached;
        uint age;
        if (ReadRadiance(key, cached, hit.t > 30.0 ? 12u : 8u, age))
            return lerp(RestoreCachedLight(cached,hit.albedo,world),cachedLight,cacheBlend);
        // Amortized World-Space Radiance Cache population for diffuse GI bounces only
        // (denoised smoothly by NRD REBLUR; reflections always evaluate exact RebuiltLight on misses
        // to avoid flickering between proxy and shadowed radiance on building facades).
        const bool amortize = !reflection && !storefront && !(qualityFlags & DisableSparseSampling);
        if (amortize && (((Hash(key) + frame) & 3u) != 0u))
        {
            const float hemiDown = saturate(-hit.worldNormal.z * 0.5 + 0.5);
            float3 proxy = hit.albedo * ambientColor * lerp(1.0, 0.85, hemiDown) * ambientScale * (1.0 - hit.ambientLoss);
            if (probeHistory && !(qualityFlags & DisableProbeReturn) && hit.t < 36.0)
                proxy += ProbeBounceWeight * (1.0 - hit.metallic) * saturate(hit.albedo) * CachedBounce(hitPos, hit.worldNormal);
            if (sunIntensity > 0.0)
                proxy += hit.albedo * sunColor * (sunIntensity * max(dot(hit.worldNormal, sunDirection), 0.0) * 0.5);
            proxy *= (1.0 - hit.metallic);
            if (world) proxy = min(proxy, ScreenRadianceLimit);
            return lerp(max(proxy, 0.0), cachedLight, cacheBlend);
        }
        writeMode = 1u;
        writeKey = key;
    }
    LightEvalOptions options = SurfaceLightOptions(reflection, storefront);
    // A reduced screen weight already excludes both local cache writes.
    options.facadeWeight = 1.0 - screenWeight;
    float3 rebuilt = RebuiltLight(hit, hitPos, viewDir, options);
    // Limit both endpoints before blending. Clipping after interpolation
    // makes the brighter estimate take over near the projection boundary.
    if (world) rebuilt = min(rebuilt,ScreenRadianceLimit);
    // Keep partial screen coverage on cache hits and misses alike. Only
    // publish the independent local estimate to avoid feeding it back.
    const float3 result = lerp(rebuilt,cachedLight,cacheBlend);
    if (!writeMode) return result;
    float3 irradiance = rebuilt / CacheAlbedo(hit.albedo);
    if (writeMode == 1u) StoreRadiance(writeKey,irradiance);
#ifndef DXR_COMPACT_TRACE
    else
    {
        uint2 at = uint2((writeKey & 1023u)*2u,1024u+((writeKey >> 10u) & 255u));
        PublishRadiance(at,writeKey >> 18u,RadianceTime(frame),irradiance);
    }
#endif
    return result;
}

// The shared scene colour can already contain the forward lens draw.
// Only the part rebuilt off screen needs the full additive contribution.
float3 VisibleEmission(float3 base, float4 emission, uint tag, float screenWeight)
{
    const float3 background = base * emission.a;
    const float replay = EmissionReplayWeight(tag,tickerInfo.w,(flags & FlagHasGlassSceneColor) != 0u,screenWeight);
    if (replay > 0.0)
        return emission.rgb - min(background, emission.rgb * replay);
    return emission.rgb;
}

// Keep the background separate until the caller applies segment fog.
// On a sky miss the native background already includes its atmosphere.
float3 PaneForeground(RayDesc ray, float reach, uint mask, float3 background,
    float4 emission, float source, uint tag, float screenWeight, out float3 backgroundTint)
{
    float3 sourceTint, surfaceLight;
    float3 through = PanePair(ray,reach,source,emission.a,mask,sourceTint,surfaceLight);
    // Remove any screen-space duplicate before applying glass attenuation.
    float3 emitted = VisibleEmission(background,emission,tag,screenWeight);
    backgroundTint = emission.a * through;
    return emitted*sourceTint + surfaceLight;
}
