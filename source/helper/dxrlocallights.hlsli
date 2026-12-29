// The previous buffer uses last frame's ranking. Zero decodes to UINT_MAX.
float AperturePower(LocalLight lamp, float3 delta, float3 n)
{
    const float d2 = dot(delta,delta);
    const float range = 1.0 - d2 * lamp.inverseRadius * lamp.inverseRadius;
    if (d2 <= 0.16 || !InApertureRange(lamp.flags,range,(passOptions.w & QuarticLights) != 0u)) return 0.0;
    return max(0.0, RadiancePeak(lamp.color) * DirectAttenuation(lamp,n,delta * rsqrt(d2),RangeAttenuation(lamp, range)));
}

float LampPower(LocalLight lamp, float3 position, float3 n)
{
    if (lamp.flags & LightFlagFill)
    {
        if (!(lamp.flags & LightFlagOccludeFill) || (lamp.flags & (LightFlagWindow | LightFlagOutdoorFill)))
            return 0.0;
        const float3 delta = lamp.position - position;
        const float d2 = dot(delta, delta);
        const float range = 1.0 - d2 * lamp.inverseRadius * lamp.inverseRadius;
        if (d2 <= 0.04 || !InApertureRange(lamp.flags, range, false)) return 0.0;
        const float3 dir = delta * rsqrt(d2);
        const float atten = (lamp.flags & LightFlagSpot)
            ? DirectAttenuation(lamp, n, dir, RangeAttenuation(lamp, range))
            : PointFillAttenuation(range, dot(n, dir));
        return max(0.0, RadiancePeak(lamp.color) * atten);
    }
    return AperturePower(lamp,lamp.position-position,n);
}

// A single pane uses a 2x2 grid. Two overlapping panes each get one
// sample per column over the full height. Keep the same random sequence
// for emission and visibility, with a tighter inset for textured edges.
float2 PaneSample(uint index, bool split, float spread, inout uint seed)
{
    float2 uv = float2(index & 1u,index >> 1u) - 0.5;
    if (split) uv.y = 0.0;
    if (flags & FlagLightingHistory)
    {
        uv.x += (Random(seed) - 0.5) * spread;
        uv.y += (Random(seed) - 0.5) * (split ? 2.0 * spread : spread);
    }
    return uv;
}

// One stratified rectangle sample determines the incident direction, projected
// solid angle, texture colour and visibility. Two overlapping lamps share four rays.
float4 SamplePane(WindowEmitter pane, float3 origin, float3 n, uint seed, bool split)
{
    const float width = length(pane.axis);
    const float2 lateral = float2(-pane.axis.y,pane.axis.x) / width;
    const float area = 4.0 * width * pane.halfHeight;
    const float2 corner = UnpackHalf2(pane.cornerUV);
    const float2 du = UnpackHalf2(pane.acrossUV) - corner;
    const float2 dv = UnpackHalf2(pane.verticalUV) - corner;
    // Keep the hint local to this rectangle. A new direction must still
    // intersect an opaque triangle before its own endpoint.
    uint hint = 0u;
    float4 sum = 0.0;
    // With temporal accumulation or NRD active, two alternating stratified samples
    // cover all four quadrants across two frames at half the ray cost.
    const bool twoTap = split || ((flags & FlagLightingHistory) != 0u);
    const uint phase = twoTap && !split ? (frame & 1u) : 0u;
    [loop]
    for (uint k = 0; k < (twoTap ? 2u : 4u); ++k)
    {
        const float2 q = PaneSample(twoTap && !split ? (k * 2u + phase) : k, split, 0.8, seed);
        const float3 delta = pane.center - origin + float3(pane.axis*q.x,pane.halfHeight*q.y);
        const float dist = length(delta);
        if (dist <= 0.15 || dist >= 8.0) continue;
        const float3 dir = delta / dist;
        const float cosine = saturate(dot(n,dir)) * abs(dot(dir.xy,lateral));
        if (cosine <= 0.001) continue;
        // Emissive transport needs visibility even with native lamp shadows disabled.
        if (LocalShadowSegment(hint,origin,dir,dist - 0.12))
        {
            sum.w += 1.0; // visibility-only fallback during the distance transition
            continue;
        }
        const float2 uv = corner + du*(0.5 + 0.5*q.x) + dv*(0.5 + 0.5*q.y*pane.verticalSign);
        const float4 texel = SampleTextureRGBA(pane.slot,uv);
        const float weight = cosine * area / (3.141593*dist*dist + area*0.25);
        sum.rgb += texel.rgb * texel.a * weight * (1.0 - smoothstep(5.0,8.0,dist));
    }
    return sum * (twoTap ? 0.5 : 0.25);
}

// A native fill is optional. Estimate direct irradiance from the visible
// rectangle even when the diffuse GI ray misses it or stops at its backing.
float3 WindowLight(float3 origin, float3 n, uint seed, uint covered)
{
    const int2 cell = int2(floor((origin.xy - gridOrigin.xy) / 24.0));
    if (any(cell < 0) || any(cell >= 16)) return 0.0;
    const uint index = cell.y * 16 + cell.x;
    uint mask = windowMasks[index >> 2u][index & 3u] & 0xffffu & ~covered;
    float best = 0.0;
    uint selected = 0u;
    [loop]
    while (mask != 0u)
    {
        const uint j = firstbitlow(mask);
        mask &= mask - 1u;
        const WindowEmitter w = windows[j];
        const float3 d = w.center - origin;
        const float width = length(w.axis);
        const float2 tangent = w.axis / width;
        const float plane = abs(dot(d.xy, float2(-tangent.y, tangent.x)));
        if (plane < 0.12 || plane >= 8.0) continue;
        const float2 excess = max(abs(float2(dot(d.xy,tangent),d.z)) - float2(width,w.halfHeight), 0.0);
        const float nearestSq = plane*plane + dot(excess,excess);
        if (nearestSq >= 64.0) continue;
        const float area = 4.0 * width * w.halfHeight;
        const float facing = dot(n,d) + abs(dot(n.xy,w.axis)) + abs(n.z)*w.halfHeight;
        const float score = saturate(facing * rsqrt(nearestSq)) * min(w.strength, 8.0) *
            area / (area + nearestSq) * (1.0 - nearestSq / 64.0);
        if (score > best) { best = score; selected = j; }
    }
    if (best < 0.002) return 0.0;
    const WindowEmitter pane = windows[selected];
    return LimitRadiance(SamplePane(pane, origin, n, seed, false).rgb * min(pane.strength, 8.0), 1.5);
}

// Keep the range of the native fill already in the HDR buffer. Its bulb can
// be metres out over the pavement, so use the pane for both facing and rays.
float WindowPower(LocalLight lamp, float3 position, float3 n)
{
    const float3 toBulb = lamp.position - position;
    const float range = 1.0 - dot(toBulb, toBulb) * lamp.inverseRadius * lamp.inverseRadius;
    if (lamp.flags & LightFlagOutdoorFill)
    {
        const float cosine = dot(n,toBulb) * rsqrt(max(0.01,dot(toBulb,toBulb)));
        return RadiancePeak(lamp.color) * PointFillAttenuation(range, cosine);
    }
    const float3 toPane = lamp.direction - position;
    if (range <= 0.0 || dot(n, toPane) <= 0.0) return 0.0;
    const float2 normal = normalize(float2(-lamp.innerCos, lamp.outerCos));
    const float side = -dot(toPane.xy, normal);
    const float sourceSide = dot(lamp.position.xy - lamp.direction.xy, normal);
    if (abs(side) < 0.12 || (abs(sourceSide) > 0.2 && side * sourceSide < 0.0)) return 0.0;
    const float wrap = saturate(dot(n, normalize(toPane)) * 0.5 + 0.5);
    return RadiancePeak(lamp.color) * RangeAttenuation(lamp, range) * wrap * wrap * 0.5;
}

float WindowOcclusion(LocalLight lamp, float3 origin, float3 n, uint seed, bool split)
{
    // Sample a compact patch in the glass plane. Full-pane emission is
    // integrated separately by WindowLight. Never offset towards the bulb.
    const float2 axis = float2(lamp.outerCos, lamp.innerCos);
    const float2 halfAxis = axis * min(1.0, 0.18 / max(length(axis), 0.001));
    const float halfHeight = min(lamp.pad.x, 0.18);
    uint hint = 0u;
    float blocked = 0.0;
    const bool twoTap = split || ((flags & FlagLightingHistory) != 0u);
    const uint phase = twoTap && !split ? (frame & 1u) : 0u;
    [loop]
    for (uint i = 0; i < (twoTap ? 2u : 4u); ++i)
    {
        const float2 uv = PaneSample(twoTap && !split ? (i * 2u + phase) : i, split, 1.0, seed);
        const float3 target = lamp.direction + float3(halfAxis * uv.x, halfHeight * uv.y);
        const float3 delta = target - origin;
        const float dist = length(delta);
        if (dist <= 0.2 || dot(n, delta) <= 0.0) continue;
        if (LocalShadowSegment(hint, origin, delta / dist, dist - 0.12)) blocked += twoTap ? 0.5 : 0.25;
    }
    return blocked;
}

// Replace only the diffuse term of a drawn exterior filler with a resident
// textured rectangle. Other fills retain the visibility-only correction.
// Return the pane's own emission and blend for the pair to combine.
float4 EvaluateStorefront(LocalLight lamp, float power, float3 position, float3 origin, float3 n,
    uint seed, bool split, inout StorefrontLighting result, inout StorefrontEmission radiance)
{
    if (lamp.flags & LightFlagOutdoorFill)
    {
        // The game already shaded this pixel. Remove only the occluded
        // fraction and keep the same two-light budget as the panel path.
        const float3 delta = lamp.position - origin;
        const float dist = length(delta);
        if (dist > 0.4)
        {
            float3 dir = delta / dist;
            if (flags & FlagLightingHistory)
                dir = normalize(delta + LampRadius(lamp) * LightDisk(dir,seed));
            if (TraceShadowAny(origin,dir,dist-0.15))
                result.shadow += power * ((lamp.flags & LightFlagDxrContact) ? 1.0 : 0.72);
        }
        return 0.0;
    }
    const uint required = FlagHasDiffuse | FlagEmissive | FlagHasEmissive;
    const uint paneIndex = uint(lamp.pad.y) - 1u;
    if ((passOptions.w & HasStorefrontEmission) && (flags & required) == required && paneIndex < 16u)
    {
        const WindowEmitter pane = windows[paneIndex];
        const float3 toPane = pane.center - position;
        const float3 toLamp = lamp.position - position;
        const float d2 = dot(toLamp, toLamp);
        // Fade back to shadow-only before the eight metre emitter cutoff.
        const float range = saturate(1.0 - d2 * lamp.inverseRadius * lamp.inverseRadius);
        const float blend = (1.0 - smoothstep(5.0, 7.5, length(toPane))) *
            saturate(pane.strength) * smoothstep(0.0, 0.3, range);
        if (pane.slot != 0u && blend > 0.0)
        {
            // Approximate deferred_lighting PS11/12's cone-free diffuse lobe.
            // Keep specular, other lamps and the ambient floor in the native frame.
            const float cosine = dot(n, toLamp) * rsqrt(max(d2, 0.01));
            const float3 nativeFill = lamp.color * PointFillAttenuation(range, cosine);
            const float4 irradiance = SamplePane(pane, origin, n, seed, split);
            const float3 emission = irradiance.rgb * min(pane.strength, 8.0);
            const float3 area = LimitRadiance(emission * lamp.color, RadiancePeak(lamp.color));
            radiance.nativeFill += nativeFill * blend;
            radiance.area += area * blend;
            result.shadow += power * irradiance.w * (1.0 - blend);
            result.covered |= 1u << paneIndex;
            return float4(LimitRadiance(emission,1.5),blend);
        }
    }
    result.shadow += power * WindowOcclusion(lamp, origin, n, seed, split);
    return 0.0;
}

// Only non-dominant lamps enter the reservoir. Its selected source still
// requires a fresh visibility test, just like either deterministic rank.
float ResampleLocalShadow(uint2 cell, uint2 pixel, float3 relativePos, float3 position, float3 n,
    uint2 best, float total, float chosenPower, inout uint chosen, inout uint state)
{
    if (!(flags & FlagReservoirs) || total < 0.002 || chosenPower <= 0.0) return 0.0;
    float sum = total;
    uint samples = 1;
    float2 grid;
    float depth, speed;
    bool valid = false;
    [branch] if (passOptions.w & HasLocalShadowHistory)
        valid = ProjectLightingReceiver(pixel,relativePos,grid,depth,speed);
    if (valid)
    {
        const int2 center = int2(grid + 0.5);
        const int2 side = (frame & 1u) ? int2(1,0) : int2(0,1);
        [loop]
        for (int j = -1; j <= 1; ++j)
        {
            const int2 tap = center + side * j;
            if (!InsideLightingGrid(tap)) continue;
            // Every cell has a fresh count, even if it had no receiver
            // or only the two dominant lamps. Skip its surface in that case.
            const int2 address = int2(tap.x * 2,tap.y);
            const uint packed = oldReservoirs[address];
            const uint count = min((packed >> 8u) & 255u, j == 0 ? 5u : 1u);
            [branch] if (!count) continue;
            const float4 guide = previousSurface[tap];
            if (!(guide.z > 0.0 && abs(guide.z - depth) <= max(0.05,0.01 * depth) &&
                dot(n,UnpackOctNormal(guide.xy)) >= 0.92)) continue;
            CountEvent(16);
            const uint oldIndex = packed & 255u;
            const uint candidate = CurrentLightIndex(oldIndex);
            if (candidate >= lightCount)
            {
                CountEvent(17);
                continue;
            }
            const LocalLight lamp = lights[candidate];
            if ((packed >> 16u) != uint(lamp.pad.y))
            {
                CountEvent(17);
                continue;
            }
            if (any(candidate == best) || (lamp.flags & (LightFlagEmergency | LightFlagFill))) continue;
            // The chosen sample already has its power at this receiver,
            // including when it came from an earlier neighbour.
            const float power = candidate == chosen ? chosenPower : LampPower(lamp,position,n);
            const float oldWeight = asfloat(oldReservoirs[address + int2(1,0)]);
            if (power <= 0.0 || !isfinite(oldWeight) || oldWeight <= 0.0) continue;
            const float weight = min(power * oldWeight, total * 2.0) * float(count);
            CountEvent(18);
            if (candidate != oldIndex) CountEvent(19);
            sum += weight;
            samples += count;
            if (Random(state) * sum < weight)
            {
                chosen = candidate;
                chosenPower = power;
            }
        }
    }
    const uint2 dest = uint2(cell.x * 2u,cell.y);
    const float estimate = sum / float(samples);
    reservoirs[dest] = chosen | (samples << 8u) | (uint(lights[chosen].pad.y) << 16u);
    reservoirs[dest + uint2(1,0)] = asuint(estimate / max(1e-6, chosenPower));
    return min(total,estimate);
}

// Keep a single inline traversal site for ordinary lamps, pairs and the
// reservoir. Revalidate each hint on its own finite shadow segment.
float3 SelectedLampShadows(uint2 best, float2 powerPair, uint chosen, float tailPower, float incident,
    float3 position, float3 origin, float3 n, uint seed, inout uint2 hints, out float3 absorption)
{
    absorption = 0.0;
    float3 blocked = 0.0;
    uint pairHint = 0u;
    [loop]
    for (uint rank = 0u; rank < 3u; ++rank)
    {
        const float power = rank == 0u ? powerPair.x : rank == 1u ? powerPair.y : tailPower;
        if (power < 0.002) continue;
        const uint index = rank == 0u ? best.x : rank == 1u ? best.y : chosen;
        LocalLight lamp = lights[index];
        const bool cache = true;
        uint key = rank == 0u ? hints.x : rank == 1u && hints.y ? hints.y : pairHint;
        float3 offset = 0.0;
        float weak = 0.0;
        [branch] if (!(qualityFlags & DisablePairedSpotlights) && HasAperturePair(lamp))
        {
            CountEvent(80);
            offset = ApertureOffset(lamp);
            const float3 toLight = lamp.position - position;
            float a = AperturePower(lamp,toLight+offset,n);
            float b = AperturePower(lamp,toLight-offset,n);
            if (b > a) offset = -offset;
            if (max(a,b) <= 0.0) offset = 0.0;
            weak = WeakerAperture(max(a,b),min(a,b),power);
            // The stochastic tail has a one-ray budget. Draw an aperture
            // with probability equal to its share of incident power.
            if (rank == 2u && weak > 0.0)
            {
                if (Random(seed) < weak) offset = -offset;
                weak = 0.0;
            }
            if (weak > 0.0) CountEvent(81);
            else CountEvent(83);
        }

        float3 jitterOffset = 0.0;
        const float3 delta = lamp.position-origin;
        const float d = length(delta);
        if (!rank && !(qualityFlags & DisableLampRadius) && (flags & FlagLightingHistory) && d > 0.6 && budgetPressure < 0.85)
            jitterOffset = LightDisk(delta/d,seed) * LampRadius(lamp);
        const float3 centre = delta + jitterOffset;
        // Preserve the actual sampled segment, including disk jitter and
        // aperture offset, for transmission through the first visible side.
        float4 visible = 0.0;
        float occluded = 0.0;
        uint retained = 0u;
        [loop]
        for (uint side = 0u; side < (weak > 0.0 ? 2u : 1u); ++side)
        {
            const float3 sampleDelta = centre + (side ? -offset : offset);
            const float dist = length(sampleDelta);
            const bool roomFill = (lamp.flags & LightFlagOccludeFill) != 0u && !(lamp.flags & LightFlagOutdoorFill);
            if (!(dist > (roomFill ? 0.25 : 0.4))) continue;
            const float3 dir = sampleDelta / dist;
            const float limit = dist - (roomFill ? 0.12 : 0.35);
            if (LocalShadowSegment(key,origin,dir,limit,cache))
            {
                occluded += side ? weak : 1.0-weak;
                if (!retained) retained = key;
            }
            else if (!side || occluded > 0.0) visible = float4(dir,limit);
        }
        if (weak > 0.0 && occluded > 0.0 && occluded < 1.0) CountEvent(82);
        // Power already includes the peak intensity, falloff and cone.
        // A neutral lamp reproduces the scalar correction exactly.
        float3 channels = 1.0;
        if ((passOptions.w & HasReceiverMaterials) && occluded > 0.0)
        {
            float peak = RadiancePeak(lamp.color);
            channels = float3(BlockedChannel(lamp.color.r,peak),BlockedChannel(lamp.color.g,peak),
                BlockedChannel(lamp.color.b,peak));
        }
        blocked += channels * (occluded * power);
        if (cache && rank < 2u)
        {
            if (!rank) hints.x = retained;
            else hints.y = retained;
            if (!pairHint) pairHint = retained;
        }
        // Keep one pane query for the strongest visible endpoint. Never
        // absorb light already removed by the opaque visibility test.
        if (!rank && !(qualityFlags & DisableVehicleTransmission) && occluded < 1.0 && d > 0.6 && d < LampTintLimit &&
            budgetPressure < 0.65 && power > incident * 0.12 && visible.w > 0.0)
        {
            RayDesc pane;
            pane.Origin = origin;
            pane.Direction = visible.xyz;
            pane.TMin = 0.04;
            pane.TMax = visible.w;
            float3 loss = (1.0 - PaneTransmission(pane,pane.TMax)) * LightingDetailWeight(d,LampTintLimit);
            absorption = loss * lamp.color * (0.32 * (1.0-occluded) * power / max(0.001,RadiancePeak(lamp.color)));
        }
    }
    return blocked * (0.45 / incident);
}

// Keep the two dominant lamps out of both the fresh and reused reservoirs.
// Otherwise a visible lamp and an occluded one alternate across adjacent pixels.
float3 LocalOcclusion(uint2 cell, uint2 pixel, float3 relativePos, float3 n, float3 origin, inout uint state,
    inout uint2 hints, out StorefrontLighting shop, out StorefrontEmission radiance)
{
    shop = (StorefrontLighting)0;
    radiance = (StorefrontEmission)0;
    const float3 position = EyePosition() + relativePos;
    if (!lightCount) return 0.0;
    const uint shadowSeed = Hash(state ^ 0x31a789d5u);
    LightIterator iter = BeginSurfaceLights(position,true);
    if (iter.cluster ? !iter.pendingWords : !HasPrimaryLamp(iter)) return 0.0;
    uint2 best = uint2(0xffffffffu, 0xffffffffu);
    float2 powerPair = 0.0;
    float total = 0.0, chosenPower = 0.0;
    uint chosen = 0, index;
    uint2 windowIndex = 0;
    float2 windowPower = 0.0;
    bool2 reserved = false;
    float windowSum = 0.0;
    [loop]
    while (NextLight(iter,index,0.0,9u,true))
    {
        if (lights[index].flags & LightFlagEmergency) continue;
        if ((flags & FlagLocalShadows) && (lights[index].flags & (LightFlagWindow | LightFlagOutdoorFill)))
        {
            const float fill = WindowPower(lights[index], position, n);
            windowSum += fill;
            if (fill < 0.002) continue;
            // Prefer fills without native contact, but preserve their actual incident power.
            const bool contact = (lights[index].flags & LightFlagDxrContact) != 0;
            if (contact != reserved.x ? contact : fill > windowPower.x)
            {
                reserved = bool2(contact, reserved.x);
                windowIndex = uint2(index, windowIndex.x);
                windowPower = float2(fill, windowPower.x);
            }
            else if (contact != reserved.y ? contact : fill > windowPower.y)
            {
                reserved.y = contact;
                windowIndex.y = index;
                windowPower.y = fill;
            }
            continue;
        }
        float power = LampPower(lights[index], position, n);
        if (power <= 0.0) continue;
        uint candidate = index;
        if (power > powerPair.y)
        {
            candidate = best.y;
            const float displaced = powerPair.y;
            if (power > powerPair.x)
            {
                best = uint2(index, best.x);
                powerPair = float2(power, powerPair.x);
            }
            else
            {
                best.y = index;
                powerPair.y = power;
            }
            power = displaced;
        }
        total += power;
        if ((flags & FlagReservoirs) && power > 0.0 && Random(state) * total < power)
        {
            chosen = candidate;
            chosenPower = power;
        }
    }
    if (powerPair.x < 0.002 && windowPower.x < 0.002) return 0.0;
    const float incident = powerPair.x + powerPair.y + total + windowSum + RadiancePeak(ambientColor) * ambientScale + 0.05;
    // A matched fill can dominate HDR by an order of magnitude. Remove its
    // blocked share separately from the conservative generic lamp correction.
    if (windowPower.x >= 0.002)
    {
        // Keep four rays per receiver even where two shops overlap.
        const bool split = reserved.y || windowPower.y >= max(0.002, 0.05 * windowPower.x);
        const float4 first = EvaluateStorefront(lights[windowIndex.x], windowPower.x, position, origin, n, state, split, shop, radiance);
        float4 second = 0.0;
        if (split)
            second = EvaluateStorefront(lights[windowIndex.y], windowPower.y, position, origin, n, Hash(state), true, shop, radiance);
        radiance.area += StorefrontBase(first.rgb,first.w,second.rgb,second.w,shop.covered);
        shop.shadow *= 0.9 / incident;
    }
    const float tailPower = ResampleLocalShadow(cell,pixel,relativePos,position,n,best,total,chosenPower,chosen,state);
    return SelectedLampShadows(best,powerPair,chosen,tailPower,incident,position,origin,n,shadowSeed,hints,shop.absorption);
}
