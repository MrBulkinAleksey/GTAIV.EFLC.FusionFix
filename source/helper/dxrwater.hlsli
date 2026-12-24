// The D3D9 water draw owns the visibility mask. Its depth is linear view Z,
// including for ocean pixels whose opaque depth is the sky.
RWTexture2D<float4> waterDelta : register(u20);
RWTexture2D<float4> previousWater : register(u21);
RWTexture2D<uint> waterNormals : register(u22);
RWTexture2D<uint> previousWaterNormals : register(u23);

static const uint WaterReflection = 1u, WaterShadow = 2u, WaterRefraction = 4u, WaterCaustics = 8u;

float2 WakeTap(uint2 p, bool broad)
{
    uint id = p.y*96u + p.x;
    uint4 words = broad ? swellSlopes[id>>3u] : wakeSlopes[id>>3u];
    uint bits = words[(id>>1u)&3u] >> ((id&1u)*16u);
    return (float2(bits&255u,(bits>>8u)&255u)-128.0)/975.0;
}

float2 WakeSlope(float3 pos, bool broad)
{
    float4 grid = broad ? swellGrid : wakeGrid;
    float2 p = (pos.xy - grid.xy)*grid.z;
    if (grid.w < 0.5 || any(p < 2.0) || any(p >= 93.0)) return 0.0;
    uint2 at = uint2(p);
    float2 f = frac(p);
    float2 slope = lerp(lerp(WakeTap(at,broad),WakeTap(at+uint2(1,0),broad),f.x),
        lerp(WakeTap(at+uint2(0,1),broad),WakeTap(at+1u,broad),f.x),f.y);
    float2 edge = min(p-2.0,93.0-p);
    return slope*saturate(min(edge.x,edge.y)*0.2);
}

float FoamTap(uint k)
{
    uint word = foamRows[k >> 5u][(k >> 3u) & 3u];
    return float((word >> ((k & 7u)*4u)) & 15u) / 15.0;
}

float WakeFoam(float2 pos)
{
    float2 p = ((pos-wakeGrid.xy)*wakeGrid.z-0.5)*0.5;
    if (wakeGrid.w < 0.5 || any(p < 0.0) || any(p >= 47.0)) return 0.0;
    uint k = uint(p.y)*48u + uint(p.x);
    float2 f = frac(p);
    return lerp(lerp(FoamTap(k),FoamTap(k+1u),f.x),
        lerp(FoamTap(k+48u),FoamTap(k+49u),f.x),f.y);
}

float2 RippleSlope(float3 pos)
{
    int2 cell = int2(floor((pos.xy - gridOrigin.xy - 64.0) / RippleCellSize));
    if (!rippleCount || any(cell < 0) || any(cell >= 32)) return 0.0;
    uint address = cell.y * 32 + cell.x;
    uint mask = rippleCells[address >> 2u][address & 3u];
    float2 slope = 0.0;
    [loop] while (mask)
    {
        uint j = firstbitlow(mask);
        mask &= mask - 1u;
        float4 src = rippleSources[j];
        const float dz = src.z - pos.z;
        if (dz < -0.85 || dz > (src.w < 0.0 ? 1.05 : 0.85)) continue;
        const float age = abs(src.w);
        const float2 delta = pos.xy - src.xy;
        const float r = length(delta);
        const float phase = r - RippleTravel(src.w);
        if (abs(phase) >= RippleHalfWidth) continue;
        const float envelope = (1.0 - smoothstep(0.0,RippleHalfWidth,abs(phase))) * saturate(1.0 - age / 1.4);
        slope += delta / max(0.1,r) * (sin(phase * 9.0) * envelope * ripplePower[j >> 2u][j & 3u]);
    }
    return clamp(slope, -0.12, 0.12);
}

float3 WaveNormal(float2 xy)
{
    return float3(xy, sqrt(saturate(1.0 - dot(xy,xy))));
}

float3 SurfaceWaveNormal(float2 xy, float3 pos, out float2 nearWake, out float2 ripple)
{
    nearWake = WakeSlope(pos,false);
    ripple = RippleSlope(pos) + nearWake + 0.42 * WakeSlope(pos,true);
    // Integer cycles per 1000 seconds keep phase continuous across the clock wrap.
    const float2 across = float2(-waterWind.y,waterWind.x);
    const float2 oblique = 0.8*waterWind.xy + 0.6*across;
    const float2 windSlope = waterWind.z * (
        0.008 * waterWind.xy * cos(dot(pos.xy,waterWind.xy)*1.12 - waterTime*(528.0*0.0062831853)) +
        0.005 * oblique * cos(dot(pos.xy,oblique)*2.65 - waterTime*(812.0*0.0062831853)));
    return normalize(WaveNormal(xy) + float3(ripple + windSlope,0.0));
}

static const float3 WaterExtinction = float3(0.55,0.26,0.18);

float3 WaterRelative(uint2 pixel, float depth)
{
    bool valid;
    const float3 v = ViewRay(UnjitteredUV(float2(pixel) + 0.5),valid);
    return valid ? v * depth : 0.0;
}

// Project a point on the same water plane into the full-resolution guide.
// Interpolate only valid water texels so a shoreline or a boat cannot bend the rays.
float3 WaterSunSlope(float4 clip, bool bounce)
{
    if (clip.w <= 0.01) return 0.0;
    const float2 uv = clip.xy / clip.w * float2(0.5,-0.5) + 0.5;
    const float2 at = uv * float2(renderSize) + jitter - 0.5;
    const int2 cell = int2(floor(at));
    if (any(cell < 0) || any(cell + 1 >= int2(renderSize))) return 0.0;
    const float2 f = frac(at);
    // At a swimmer's eye height adjacent water texels can be far apart
    // in view depth. Allow one pixel of slope on the same raster plane.
    float tolerance = 0.02;
    if (bounce)
    {
        const float2 dz = abs(clipToRelativeWorld[2].xy) * (2.0 / float2(renderSize));
        tolerance = clamp((dz.x + dz.y) * clip.w / max(0.05,waterBounce.z),0.02,0.12);
    }
    float2 normalXY = 0.0;
    float weight = 0.0;
    [unroll]
    for (int k = 0; k < 4; ++k)
    {
        const int2 corner = int2(k & 1,k >> 1);
        const float4 g = waterGuide[cell + corner];
        if (g.z <= 0.0 || !all(isfinite(g)) || abs(g.z - clip.w) > max(0.08,tolerance * clip.w)) continue;
        const float2 w = lerp(1.0 - f,f,float2(corner));
        weight += w.x * w.y;
        normalXY += g.xy * (w.x * w.y);
    }
    if (weight <= 0.5) return 0.0;
    const float3 n = WaveNormal(normalXY / weight);
    if (bounce)
    {
        const float3 up = reflect(-sunDirection,n);
        if (up.z <= 0.08) return 0.0;
        return float3(up.xy / up.z, smoothstep(0.5,1.0,weight) * smoothstep(0.08,0.25,up.z));
    }
    const float3 ray = refract(-sunDirection,n,0.7502);
    if (ray.z >= -0.05) return 0.0;
    return float3(ray.xy / -ray.z, smoothstep(0.5,1.0,weight));
}

// Midpoints of six equal sectors in a half-turn, starting at 15 degrees.
// Keep the heavy sampling loop rolled without evaluating sin/cos per pair.
static const float2 WaterFocusAxes[6] = {
    float2( 0.965925826,0.258819045), float2( 0.707106781,0.707106781),
    float2( 0.258819045,0.965925826), float2(-0.258819045,0.965925826),
    float2(-0.707106781,0.707106781), float2(-0.965925826,0.258819045)
};

// The derivative of the game's bilinear wave map jumps at texel boundaries.
// Estimate the Jacobian of the refracted footprint over a disk in metres.
// Opposite samples cancel uniform tilt. The six axes have sum(axis * axis^T) = 3 I.
float WaterFocus(float3 relativePos, float drop)
{
    if (drop < 0.06 || drop >= 6.0) return 0.0;
    const float radius = 0.12 + 0.06 * saturate(drop * 0.5);
    const float4 centre = mul(worldToClip,float4(relativePos,0.0));
    float2 dx = 0.0, dy = 0.0;
    float support = 0.0;
    [loop]
    for (int i = 0; i < 6; ++i)
    {
        const float2 axis = WaterFocusAxes[i];
        // Opposite donors share one projected offset before perspective division.
        const float4 offset = mul(worldToClip,float4(axis * radius,0.0,0.0));
        const float3 plus = WaterSunSlope(centre + offset,false);
        // A missing donor gives the pair zero weight. Still count the
        // axis as visited when testing the remaining support below.
        [branch] if (plus.z > 0.0)
        {
            const float3 minus = WaterSunSlope(centre - offset,false);
            const float w = min(plus.z,minus.z);
            const float2 change = (plus.xy - minus.xy) * w;
            dx += axis.x * change;
            dy += axis.y * change;
            support += w;
        }
        if (!WaterFocusPossible(support,5u - uint(i))) return 0.0;
    }
    const float scale = drop / (6.0 * radius);
    const float2 a = float2(1,0) + dx * scale;
    const float2 b = float2(0,1) + dy * scale;
    const float focus = WaterConcentration(a.x * b.y - a.y * b.x);
    return focus * smoothstep(2.0,5.5,support) * (1.0 - smoothstep(2.0,6.0,drop));
}

float FoamNoise(float2 p)
{
    const int2 cell = int2(floor(p));
    const float2 f = smoothstep(0.0,1.0,frac(p));
    float result = 0.0;
    [unroll]
    for (int i = 0; i < 4; ++i)
    {
        const int2 corner = int2(i & 1,i >> 1);
        const uint2 key = asuint(cell + corner);
        const float2 w = lerp(1.0 - f,f,float2(corner));
        result += w.x * w.y * float(Hash(key.x * 73856093u ^ key.y * 19349663u) >> 8) * (1.0 / 16777216.0);
    }
    return result;
}

// Look across the water plane in metres. Only accept a break in the mask
// with nearby static solid geometry, so screen edges, swimmers and boats stay clear.
float WaterContact(float3 relativePos, float4 clip)
{
    if (clip.w <= 0.01) return 0.0;
    const float2 uv = clip.xy / clip.w * float2(0.5,-0.5) + 0.5;
    const int2 tap = int2(floor(uv * float2(renderSize) + jitter));
    if (any(tap < 0) || any(tap >= int2(renderSize))) return 0.0;
    if (waterGuide[tap].z > 0.0) return 0.0;
    if (!WaterShoreMaterial(LightingMaterialClass(uint2(tap))) || ReceiverReactivity(uint2(tap)) > 0.02) return 0.0;
    bool valid;
    const float3 hit = RelativeWorldAt(tap,valid) - relativePos;
    if (!valid || hit.z < -0.06) return 0.0;
    return (1.0 - smoothstep(0.08,0.42,length(hit.xy))) * (1.0 - smoothstep(0.12,0.48,abs(hit.z)));
}

float ShoreFoam(float3 relativePos, float2 slope, float dist, out float2 breaker)
{
    breaker = 0.0;
    float2 shore = 0.0;
    if (dist >= 42.0) return 0.0;
    // Opposite taps have equal radii. Project each offset once and
    // divide by the individual clip W only inside WaterContact.
    const float4 centre = mul(worldToClip,float4(relativePos,0.0));
    static const float2 axes[4] = {
        float2(1,0), float2(0.707106781,0.707106781),
        float2(0,1), float2(-0.707106781,0.707106781)
    };
    float contact = 0.0;
    [unroll]
    for (int i = 0; i < 4; ++i)
    {
        const float2 axis = axes[i];
        const float4 offset = mul(worldToClip,float4(axis * ((i & 1) ? 0.32 : 0.16),0.0,0.0));
        const float plus = WaterContact(relativePos,centre + offset);
        const float minus = WaterContact(relativePos,centre - offset);
        shore += axis * (plus - minus);
        contact += plus + minus;
    }
    if (contact <= 0.0) return 0.0;
    const float2 p = (EyePosition().xy + relativePos.xy) + slope * 0.12;
    // Periodic drift keeps the 1000-second clock wrap continuous.
    const float2 drift = float2(sin(waterTime * 1.25663706),cos(waterTime * 0.9424778));
    const float swell = FoamNoise(p * 2.7 + drift * 0.45);
    const float2 q = float2(p.x + p.y,p.y - p.x);
    const float bubbles = FoamNoise(q * 9.0 - drift + swell * 1.5);
    const float fade = 1.0 - smoothstep(22.0,42.0,dist);
    const float runup = saturate(contact*0.32);
    const float phase = waterTime*2.51327412 - runup*3.0 + swell;
    const float crest = smoothstep(-0.2,0.9,sin(phase));
    breaker = shore/max(1.0,length(shore)) * (cos(phase)*runup*fade*(0.035+0.055*saturate(waterWind.z)));
    const float band = saturate(runup*(0.65+0.7*crest) + (swell-0.5)*0.6);
    return 0.78 * band * smoothstep(0.16,0.72,bubbles + band * 0.24) * fade;
}

float WaterReach()
{
    return min(maxRayDistance, 160.0) * (1.0 - 0.45 * budgetPressure);
}

bool WaterSample(float4 g)
{
    return g.z > 0.0 && g.z < WaterReach() && all(isfinite(g));
}

[numthreads(8,8,1)]
void ClassifyWater(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    const uint stateIndex = WaterTileStateBase(renderSize.x,renderSize.y) +
        group.y * ((renderSize.x + 15u) / 16u) + group.x;
    if (lane == 0u)
    {
        occupied = 0u;
        priorTileState = 0u;
        [branch] if ((waterHistory & ReuseWaterHistory) && !(disabledOptimizations & DisableLightingStores))
            priorTileState = PreviousTileState(workList[stateIndex],frame);
    }
    GroupMemoryBarrierWithGroupSync();
    const bool inside = all(id.xy * 2u < renderSize);
    const bool wet = inside && WaterSample(waterGuide[LightingPixel(id.xy)]);
    if (WaveActiveAnyTrue(wet) && WaveIsFirstLane()) InterlockedOr(occupied, 1u);
    GroupMemoryBarrierWithGroupSync();
    if (lane == 0u && waterFlags)
        workList[stateIndex] = NextTileState(priorTileState,frame,occupied,false,false);
    if (occupied)
    {
        if (lane == 0u)
        {
            uint index;
            InterlockedAdd(workList[WaterTileCountIndex], 1u, index);
            workList[WaterTileBase(renderSize.x,renderSize.y) + index] = group.x | (group.y << 16);
        }
    }
    else if (inside && waterFlags && ClearedTileHistories(priorTileState) < 2u)
    {
        // Both alternating delta textures must report zero depth before
        // a dry tile can skip stores. Old normal tags are then unreachable.
        waterDelta[id.xy] = 0.0;
    }
}

struct WaterProjection
{
    float3 relativePos;
    float3 virtualHit;
    float2 normalXY;
    float ssr;
    float travel;
    bool remote;
    bool reuse;
};

float4 EvaluateWater(uint2 pixel, out uint stamp, out WaterProjection projection)
{
    projection = (WaterProjection)0;
    stamp = 0u;
    const float4 g = waterGuide[pixel];
    if (!WaterSample(g)) return 0.0;
    const float3 relativePos = WaterRelative(pixel,g.z);
    const float dist = length(relativePos);
    const float reach = WaterReach();
    if (dist < 0.05 || dist >= reach) return 0.0;
    const float3 pos = EyePosition() + relativePos;
    const float3 view = relativePos / dist;
    float2 nearWake, ripple;
    float2 breaker;
    float surf = ShoreFoam(relativePos,g.xy,dist,breaker);
    const float3 n = normalize(SurfaceWaveNormal(g.xy,pos,nearWake,ripple)+float3(breaker,0.0));
    const float cosine = saturate(dot(-view,n));
    if (cosine <= 0.0) return 0.0;
    CountEvent(11);
    const float fresnel = WaterFresnel(cosine);
    const float3 base = max(sceneColor[pixel].rgb,0.0);
    const float transmitted = (1.0 - fresnel) * (1.0 - g.w);
    float3 delta = 0.0;
    float3 virtualWaterHit = relativePos;
    bool rejectHistory = dot(ripple,ripple) > 0.000025;
    bool dynamicReflection = false;
    uint kind = 0u;
    uint state = Hash(pixel.x + pixel.y * renderSize.x + frame * 0x9e3779b9u + 1u);
    const float3 above = pos + float3(0,0,0.045);
    const float nl = saturate(dot(n,sunDirection));
    const bool sunlit = sunIntensity > 0.0 && nl > 0.0 && sunDirection.z > 0.0;
    const bool focusSun = (waterFlags & WaterCaustics) && sunlit && dist < 45.0 && 1.0 - fresnel > 0.02;
    bool blocked = false;
    if ((waterFlags & (WaterShadow | WaterCaustics)) && sunlit)
    {
        const float3 dir = normalize(sunDirection + LightDisk(sunDirection,state) * SunTangent());
        // Keep the random sequence for rough reflections. Beyond the foam
        // and caustics ranges only a shadow on the water needs visibility.
        if ((waterFlags & WaterShadow) || focusSun || dist < 42.0)
        {
            CountEvent(13);
            blocked = TraceShadowAny(above,dir,min(maxRayDistance,120.0));
        }
        if (blocked && (waterFlags & WaterShadow))
        {
            const float3 direct = max(0.0, sunColor * sunIntensity * nl);
            delta -= base * transmitted * 0.42 * direct / (direct + ambientColor * ambientScale + 0.05);
            kind |= 1u;
        }
    }

    if ((waterFlags & WaterReflection) && g.w < 0.85 && waterIntensity > 0.0)
    {
        RayDesc ray;
        ray.Origin = above;
        ray.Direction = reflect(view,n);
        ray.TMin = 0.05;
        ray.TMax = maxRayDistance * (1.0 - budgetPressure * 0.45);
        if (ray.Direction.z > 0.0)
        {
            const float rough = 0.015 + 0.09 * saturate(length(g.xy) + surfaceWetness.w * 0.35);
            if (flags & FlagRoughRays)
                ray.Direction = normalize(ray.Direction + LightDisk(ray.Direction,state) * min(rough,ray.Direction.z));
            HitInfo hit;
            CountEvent(12);
            const bool solid = TraceMaterial(ray,RAY_FLAG_NONE,budgetPressure > 0.5,hit,dist < 30.0);
            const float reachHit = solid ? hit.t : ray.TMax;
            float t;
            uint dynamicEmission;
            const float4 emission = ReflectionEmission(ray,reachHit,t,dynamicEmission,EmitterCoverOwner(hit),ThinPaneMask);
            // An invisible sprite must not claim a virtual hit or invalidate history.
            if (HasReflectionEndpoint(solid,t,emission.a,RadiancePeak(emission.rgb)))
            {
                rejectHistory = rejectHistory || dynamicEmission != 0u;
                kind |= 2u;
                float3 radiance = 0.0;
                float confidence = 0.0;
                [branch] if (solid && emission.a > 0.0)
                {
                    radiance = ShadeHit(hit,ray.Origin + hit.t * ray.Direction + hit.paneOffset,
                        EyePosition(),-ray.Direction,rough,false,confidence,1.0,true);
                    virtualWaterHit = VirtualReflectionPoint(relativePos,view,hit.t,n,hit.paneOffset + hit.motion.xyz);
                    if (!hit.dynamic && !any(hit.paneOffset != 0.0)) projection.travel = hit.t;
                    dynamicReflection = hit.dynamic;
                    rejectHistory = rejectHistory || (hit.dynamic && !(hit.motion.w > 0.0)) || hit.ticker || hit.emissionChanged;
                }
                else
                {
                    // An opaque emitter hides the surface behind it. On a
                    // miss it is also the only finite reflection endpoint.
                    virtualWaterHit = VirtualReflectionPoint(relativePos,view,t,n,0.0);
                }
                const float fill = (1.0 - g.w) * (1.0 - smoothstep(0.6,0.85,g.w));
                float3 backgroundTint;
                const float3 foreground = PaneForeground(ray,reachHit,ThinPaneMask,
                    radiance,emission,t,dynamicEmission,confidence,backgroundTint);
                const float3 reflected = LimitRadiance(radiance * backgroundTint + foreground,6.0);
                const float4 air = ReflectedLayerAir(ray,t > 0.0 ? t : hit.t,emission.a,!solid);
                // Replace only the covered part of the native water on a sky
                // miss. Never clamp or fog the original sky a second time.
                const float3 replaced = ReplacedWaterColor(base,backgroundTint,solid);
                delta += (reflected * air.a + air.rgb - replaced) * (fresnel * fill * waterIntensity);
            }
        }
    }

    const bool caustics = focusSun && !blocked;
    // SSR confidence controls the reflection fill, not the visibility of sunlight on the bed.
    const bool refracting = (waterFlags & WaterRefraction) && transmitted > 0.02 && dist < 45.0;
    if (refracting || caustics)
    {
        RayDesc ray;
        ray.Origin = pos - float3(0,0,0.035);
        ray.Direction = refract(view,n,0.7502);
        ray.TMin = 0.03;
        ray.TMax = 12.0;
        HitInfo bottom;
        if (ray.Direction.z < -0.02) CountEvent(14);
        if (ray.Direction.z < -0.02 && TraceMaterial(ray,RAY_FLAG_NONE,false,bottom))
        {
            CountEvent(15);
            kind |= 4u;
            rejectHistory = rejectHistory || bottom.dynamic;
            // Reuse the refraction hit for shallow, gently sloping beaches.
            const float drop = -ray.Direction.z * bottom.t;
            if (dist < 42.0 && drop < 1.2 && !bottom.dynamic)
            {
                const float grain = FoamNoise(pos.xy*3.4);
                const float front = sin(waterTime*2.51327412 + drop*6.0 + grain);
                surf = max(surf, smoothstep(0.55,0.98,front)*(1.0-smoothstep(0.2,1.2,drop)) *
                    (1.0-smoothstep(22.0,42.0,dist))*grain*0.68);
            }
            const float3 transmission = exp(-bottom.t * WaterExtinction) *
                ((1.0 - fresnel) * (1.0 - smoothstep(25.0,45.0,dist)));
            if (refracting)
            {
                const float3 floorLight = RebuiltLight(bottom,ray.Origin + bottom.t * ray.Direction,-ray.Direction,SurfaceLightOptions());
                delta += (LimitRadiance(floorLight,2.0) - base) * transmission * (0.6 * (1.0 - g.w));
            }
            if (caustics)
            {
                const float focus = WaterFocus(relativePos,drop);
                delta += transmission * bottom.albedo * sunColor * sunIntensity * (0.55 * nl * focus);
            }
        }
    }
    float foam = surf;
    [branch] if (dist < 36.0 && wakeGrid.w >= 0.5)
    {
        const float wake = max(WakeFoam(pos.xy),smoothstep(0.038,0.105,length(nearWake)));
        if (wake > 0.0)
        {
            const float bubbles = FoamNoise(pos.xy*1.6 - waterWind.xy*sin(waterTime*0.2513274));
            foam = max(foam,wake * (0.25 + 0.5 * bubbles) * (1.0-smoothstep(16.0,36.0,dist)));
        }
    }
    const bool remote = WaterFollowsReflection(kind,fresnel,foam);
    // Refraction and foam are only known now. Never blend a moving hit
    // using the receiver's projection when the two paths diverge.
    rejectHistory = rejectHistory || (dynamicReflection && !remote) || foam > 0.01 || dot(breaker,breaker) > 0.000025;
    if (foam > 0.0)
    {
        const float3 direct = !blocked && sunDirection.z > 0.0 ? sunColor * sunIntensity * nl : 0.0;
        const float3 white = float3(0.77,0.84,0.85) * max(0.0,ambientColor * ambientScale + direct);
        delta = lerp(delta,white - base,foam);
    }
    delta *= 1.0 - smoothstep(0.7 * reach,reach,dist);
    if (!all(isfinite(delta))) return 0.0;
    const uint2 xy = uint2(round(saturate(n.xy * 0.5 + 0.5) * 1023.0));
    // Resolve also needs sun visibility when only caustics are enabled.
    // Keep the original shadow history comparison when shadows are off.
    const uint visibility = waterBounce.w > 0.0 && (!sunlit || blocked) ? 1u : 0u;
    stamp = xy.x | (xy.y << 10u) | (uint(round(saturate(g.w)*255.0)) << 20u) |
        WaterHistoryFlags(kind | visibility,rejectHistory,dynamicReflection);
    projection.relativePos = relativePos;
    projection.virtualHit = virtualWaterHit;
    projection.normalXY = n.xy;
    projection.ssr = g.w;
    projection.remote = remote;
    projection.reuse = !rejectHistory;
    return float4(delta, g.z);
}

// One entry per cell. Dry cells, emitters, moving geometry and mixed
// reflection/refraction paths cannot donate a virtual distance.
groupshared float4 waterTravel[64];
groupshared uint waterTravelTag[64];

float3 FilterWaterProjection(WaterProjection projection, uint lane, uint stamp, float depth)
{
    const float travel = projection.travel;
    const float dist = length(projection.relativePos);
    const int2 cell = int2(lane & 7u,lane >> 3u);
    float sum = 0.0, weight = 4.0;
    [unroll]
    for (int i = 0; i < 4; ++i)
    {
        const int2 p = cell + VirtualNeighbours[i];
        if (any(p < 0) || any(p >= 8)) continue;
        const int k = p.y * 8 + p.x;
        const float4 tap = waterTravel[k];
        const float2 dn = tap.zw - projection.normalXY;
        if (!WaterHistoryMatches(waterTravelTag[k],stamp,true) || abs(tap.y-depth) > 0.015*depth ||
            dot(dn,dn) > 0.0016) continue;
        const float w = VirtualTravelWeight(dist,travel,tap.x);
        sum += w * (tap.x - travel);
        weight += w;
    }
    return projection.virtualHit + projection.relativePos * (sum / (weight * dist));
}

float4 ReuseWater(float4 value, WaterProjection projection, uint stamp, float3 virtualWaterHit)
{
    float3 delta = value.rgb;
    const bool remote = projection.remote;
    const float3 relativePos = projection.relativePos;
    // Project the virtual object for reflection-dominated pixels. Keep
    // receiver depth for validation, as the target stores water depth.
    const float4 receiverPrev = mul(relativeWorldToPreviousClip,float4(relativePos,1.0));
    const float4 prev = remote ? mul(relativeWorldToPreviousClip,float4(virtualWaterHit,1.0)) : receiverPrev;
    if (prev.w > 0.01 && receiverPrev.w > 0.01)
    {
        const float2 q = PreviousRaster(prev);
        int2 tap;
        if (PreviousCell(q,tap))
        {
            const float4 old = previousWater[tap];
            if (old.w > 0.0 && abs(old.w - receiverPrev.w) < max(0.08,0.025 * receiverPrev.w))
            {
                const uint tag = previousWaterNormals[tap];
                if (!WaterHistoryMatches(tag,stamp,(waterFlags & WaterShadow) != 0u)) return float4(delta, value.w);
                const float2 oldXY = float2(tag & 1023u,(tag >> 10u) & 1023u) * (2.0 / 1023.0) - 1.0;
                const float oldSSR = float((tag >> 20u) & 255u) / 255.0;
                const float keep = (1.0 - smoothstep(0.005,0.08,length(oldXY-projection.normalXY))) *
                    (1.0 - smoothstep(0.03,0.3,abs(oldSSR-projection.ssr)));
                const float3 limit = 0.035 + 0.45 * abs(delta);
                delta = lerp(delta,clamp(old.rgb,delta-limit,delta+limit),0.7 * keep);
            }
        }
    }
    return float4(delta, value.w);
}

[numthreads(8,8,1)]
void TraceWater(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    bool dispatched = true;
    if (waterHistory & WaterTileDispatch)
    {
        const uint index = TileListIndex(group.x,group.y);
        dispatched = index < workList[WaterTileCountIndex];
        if (dispatched)
        {
            const uint tile = workList[WaterTileBase(renderSize.x,renderSize.y) + index];
            id.xy = uint2(tile & 65535u, tile >> 16) * 8u + (id.xy & 7u);
        }
    }
    const bool inside = dispatched && all(id.xy * 2u < renderSize);
    uint stamp = 0u;
    WaterProjection projection = (WaterProjection)0;
    float4 value = 0.0;
    if (inside) value = EvaluateWater(LightingPixel(id.xy),stamp,projection);
    if ((waterHistory & ReuseWaterHistory) && (flags & FlagHistoryValid))
    {
        float3 virtualHit = projection.virtualHit;
        if ((waterFlags & WaterReflection) && !(disabledOptimizations & DisableTemporalTile))
        {
            const bool donor = projection.reuse && projection.remote && projection.travel > 0.0;
            waterTravel[lane] = donor ? float4(projection.travel,value.w,projection.normalXY) : 0.0;
            waterTravelTag[lane] = stamp;
            // Padded cells in the final tile participate in this barrier too.
            GroupMemoryBarrierWithGroupSync();
            if (donor) virtualHit = FilterWaterProjection(projection,lane,stamp,value.w);
        }
        if (projection.reuse) value = ReuseWater(value,projection,stamp,virtualHit);
    }
    if (!inside) return;
    waterDelta[id.xy] = value;
    // As in ClassifyWater, zero depth invalidates any previous normal tag.
    if (value.w > 0.0) waterNormals[id.xy] = stamp;
}

// Gather the sun visibility already traced for the current water surface.
// A dry cell has no valid normal tag. Use the rotating sample centres, so a
// stationary shadow does not move by one pixel every checkerboard phase.
float WaterSunVisibility(float2 raster)
{
    const float2 cell = LightingGrid(raster,frame);
    const int2 base = int2(floor(cell));
    const float2 f = frac(cell);
    float lit = 0.0;
    [unroll]
    for (int i = 0; i < 4; ++i)
    {
        const int2 corner = int2(i & 1, i >> 1);
        // The clamped grid reaches beyond its last cell only through a
        // zero-weight corner. Skip those reads at interior centres too.
        const float2 weight = lerp(1.0 - f,f,float2(corner));
        const float contribution = weight.x * weight.y;
        [branch] if (!(contribution > 0.0)) continue;
        const int2 p = base + corner;
        [branch] if (!(waterDelta[p].w > 0.0)) continue;
        if (waterNormals[p] & (1u << 28u)) continue;
        lit += contribution;
    }
    return lit;
}

// Approximate the inverse map on a flat water plane, then measure how
// neighbouring reflected rays concentrate at the receiver's height.
// Only visible, sunlit water can light a facing hull or quay.
float3 ReflectedWaterLight(float3 relativePos, float3 n, float rise, float reach)
{
    const float facing = dot(n,float3(sunDirection.xy,-sunDirection.z));
    if (facing <= 0.0) return 0.0;
    const float3 waterPoint = float3(relativePos.xy + waterBounce.xy * rise,-waterBounce.z);
    const float4 clip = mul(worldToClip,float4(waterPoint,0.0));
    if (clip.w <= 0.05) return 0.0;
    const float2 at = (clip.xy / clip.w * float2(0.5,-0.5) + 0.5) * float2(renderSize) + jitter;
    const float2 edge = min(at,float2(renderSize) - at);
    if (!all(edge > 1.0)) return 0.0;
    const float visibility = WaterSunVisibility(at);
    [branch] if (visibility <= 0.0) return 0.0;

    // World-space offsets keep the ripple scale independent of resolution.
    const float radius = 0.10 + 0.06 * saturate(rise);
    const float4 x = mul(worldToClip,float4(radius,0,0,0));
    const float3 right = WaterSunSlope(clip + x,true), left = WaterSunSlope(clip - x,true);
    // Both axes are required. Skip eight guide taps at broken shorelines.
    const float horizontal = min(right.z,left.z);
    [branch] if (horizontal <= 0.0) return 0.0;
    const float4 y = mul(worldToClip,float4(0,radius,0,0));
    const float3 top = WaterSunSlope(clip + y,true), bottom = WaterSunSlope(clip - y,true);
    const float support = min(horizontal,min(top.z,bottom.z));
    const float scale = rise / (2.0 * radius);
    const float2 a = float2(1,0) + (right.xy - left.xy) * scale;
    const float2 b = float2(0,1) + (top.xy - bottom.xy) * scale;
    const float focus = WaterConcentration(a.x * b.y - a.y * b.x);
    const float fade = smoothstep(0.025,0.16,rise) * (1.0 - smoothstep(0.65,2.4,rise)) *
        (1.0 - smoothstep(14.0,24.0,reach)) * smoothstep(1.0,14.0,min(edge.x,edge.y));
    return sunColor * (waterBounce.w * facing * visibility * support * focus * fade);
}

float3 ResolveWater(uint2 pixel, float4 guide)
{
    // Only the correction vanishes here. ResolveLighting still composites
    // fog and spray over the original water colour at the horizon.
    [branch] if (!WaterResolvePossible(guide.z,WaterReach())) return 0.0;
    float3 sum = 0.0;
    float weights = 0.0;
    // Bracket the pixel on each axis. A traced coordinate needs no
    // neighbour on that axis, including a clamped last row or column.
    const int2 home = int2(pixel / 2u);
    const int2 direction = int2(pixel) - int2(LightingPixel(uint2(home)));
    if (all(direction == 0)) return waterDelta[home].rgb;
    [unroll]
    for (int k = 0; k < 4; ++k)
    {
        const int2 corner = int2(k & 1,k >> 1);
        if (any(corner > abs(direction))) continue;
        const int2 cell = home + corner * direction;
        if (any(cell < 0) || any(cell * 2 >= int2(renderSize))) continue;
        const float4 value = waterDelta[cell];
        const float depthWeight = saturate(1.0 - abs(value.w-guide.z) / WaterDepthBand(guide.z));
        [branch] if (value.w <= 0.0 || depthWeight <= 0.0) continue;
        const float4 other = waterGuide[LightingPixel(uint2(cell))];
        const float2 slope = other.xy - guide.xy;
        const float w = exp2(-95.0 * dot(slope,slope)) * depthWeight *
            saturate(1.0 - abs(other.w-guide.w) * 3.0);
        sum += value.rgb * w;
        weights += w;
    }
    // All supported samples are equally far away (one or two squared
    // pixels). Keep the original Gaussian attenuation for weak support.
    const float minimum = all(direction != 0) ? 0.48 : 0.24;
    return sum / max(minimum,weights);
}
