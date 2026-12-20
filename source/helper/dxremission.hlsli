// Tags fit exactly in half precision. Zero is static, one is ambiguous.
// Record dark lenses too, before any rejection on brightness or phase.
static const uint FirstControlTag = 2u;
static const uint SirenTag = 2047u; // exact in FP16, never reuse the previous flash
static const uint FirstBandTag = 1025u;
static const uint FirstLampTag = FirstBandTag + 16u * 32u; // band, revision and on/off state
uint MergeEmissionTag(uint prior, uint tag)
{
    return prior == 0u || prior == tag ? tag : 1u;
}

// Forward emissive materials are blended over the solid scene and never block a reflection or a shadow ray.
// Night materials and strong neon signs use SRCALPHA/ONE; ordinary emissive materials use SRCALPHA/INVSRCALPHA.
// Return reflected emissive colour and the fraction of the solid behind it that remains visible.
uint OccupiedColumn(uint2 cell, uint kind)
{
    uint column = cell.y * 16u + cell.x;
    if (kind == 2u) return tickerCells[column].w;
    uint i = kind * 256u + column;
    return visibilityColumns[i >> 2u][i & 3u];
}

// Test the entire swept box of a short segment. Longer or uncertain
// segments keep the hardware path without truncating their range.
bool EmptySegment(RayDesc ray, uint kind)
{
    const uint counter = kind == 2u ? 84u : 36u + 2u * kind;
    CountEvent(counter);
    if (uncertainBounds & (1u << kind)) return false;
    // No geometry of this kind anywhere, including beyond the grid.
    if (!(uncertainBounds & (256u << kind)))
    {
        CountEvent(counter + 1u);
        return true;
    }
    float3 a = (ray.Origin - visibilityOrigin) * float3(0.0625,0.0625,0.25);
    float3 axis = ray.Direction * float3(0.0625,0.0625,0.25);
    float3 b = a + axis * ray.TMax;
    a += axis * ray.TMin;
    if (any(min(a,b) < 0.0) || any(max(a,b) >= float3(16,16,32))) return false;
    uint3 lo = uint3(min(a,b)), hi = uint3(max(a,b));
    if (any(hi.xy - lo.xy > 1u)) return false;
    uint mask = (0xffffffffu << lo.z) & (0xffffffffu >> (31u-hi.z));
    uint occupiedBits = OccupiedColumn(lo.xy,kind) | OccupiedColumn(hi.xy,kind);
    if (all(lo.xy != hi.xy))
        occupiedBits |= OccupiedColumn(uint2(lo.x,hi.y),kind) | OccupiedColumn(uint2(hi.x,lo.y),kind);
    if (occupiedBits & mask) return false;
    CountEvent(counter + 1u);
    return true;
}

float3 BetweenEmitters(RayDesc ray, float nearT, float farT, uint mask);

float3 TransformSurfaceNormal(float3x4 transform, float3 local);

// Each transparent layer can have its own UV tiling and animation. The
// transformed unit normal has the triangle's world/object area ratio as
// its length. Project that area onto the plane perpendicular to the ray.
float ProjectedFootprint(uint uvBase, uint tri, float3 areaNormal, float3 direction, float distanceToLayer, float uvArea)
{
    if (uvBase <= tri || uvArea <= 0.0) return 0.0;
    float density = asfloat(surfaceUvs.Load((uvBase-1u-tri)*4u));
    if (!(density > 0.0) || !isfinite(density)) return 0.0;
    float projected = max(abs(dot(areaNormal,direction)),0.15*length(areaNormal));
    float footprint = distanceToLayer*PixelCone()*density*sqrt(uvArea/max(1e-6,projected));
    return isfinite(footprint) ? footprint : 0.0;
}

float ProjectedTextureLod(uint slot, uint normalBase, uint uvBase, uint tri, float3x4 transform,
    float3 direction, float distanceToLayer, float uvArea)
{
    float3 local = UnpackOctUint(surfaceNormals.Load((normalBase+tri)*4u));
    return MaterialLod(slot,ProjectedFootprint(uvBase,tri,TransformSurfaceNormal(transform,local),
        direction,distanceToLayer,uvArea));
}

struct EmissionHits
{
    float depths[4];
    float4 layers[4]; // premultiplied colour, remaining transmission
    uint controlled; // one bit per sorted layer for guided blocker tolerance
    uint count;
};

EmissionHits GatherEmission(RayDesc ray, float solidDistance, out uint animatedHit,
    bool lighting, uint coverOwner, bool mainReflection)
{
    animatedHit = 0u;
    EmissionHits hits = (EmissionHits)0;
    if ((flags & FlagHasEmissive) == 0u) return hits;
    // Retain the placement tolerance for ordinary sign overlays.
    ray.TMax = min(ray.TMax, solidDistance + (coverOwner ? 0.16 : 0.03));
    if (ray.TMax <= ray.TMin) return hits;
    if (EmptySegment(ray,1u)) return hits;
    RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> query;
    CountEvent(8);
    query.TraceRayInline(emitterScene, RAY_FLAG_NONE, EmissiveMask, ray);
    // Ray-query candidates arrive in traversal order. Keep the four closest layers and composite them front to back
    // so an opaque sign in front of another sign does not double their brightness.
    while (query.Proceed())
    {
        if (query.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE)
            continue;
        const float t = query.CandidateTriangleRayT();
        if (hits.count == 4u)
        {
            if (t >= hits.depths[3]) continue;
        }
        const uint4 meta = instanceMeta.Load4(query.CandidateInstanceID() * MetaStride);
        const uint family = instanceMeta.Load(query.CandidateInstanceID()*MetaStride + MetaExtraFlags);
        const bool controlledEmitter = (family & 8192u) != 0u;
        const uint lensRow = (family >> 24u) - 1u;
        const bool inspect = mainReflection && controlledEmitter && lensRow < 64u && debugView == 7u && (flags & FlagProfile);
        const uint report = LENS_START + lensRow * LENS_WORDS;
        uint channelMask = 0u;
        if (inspect)
        {
            const uint colors = instanceMeta.Load(query.CandidateInstanceID() * MetaStride + MetaColorOffset);
            const uint3 channels = colors ? surfaceUvs.Load3(colors * 4u + query.CandidatePrimitiveIndex() * 12u) >> 24u : uint3(15,15,15);
            channelMask = (1u << min(channels.x,15u)) | (1u << min(channels.y,15u)) | (1u << min(channels.z,15u));
            InterlockedOr(workList[report], channelMask);
        }
        const uint4 offsets = instanceMeta.Load4(query.CandidateInstanceID() * MetaStride + MetaUvOffset);
        const uint materialFlags = meta.y >> 24;
        const uint bandId = offsets.w & 0x1fffu;
        const bool banded = (materialFlags & 64u) && bandId && bandId <= emissionBandCount;
        const bool solidBand = banded && (offsets.w & 0x2000u);
        if ((!solidBand && meta.z == 0u) || !KeepLod(instanceMeta.Load(query.CandidateInstanceID()*MetaStride + MetaSurface),ray.Direction))
            continue;
        // The emitter and world structures may share a coplanar surface.
        // The sign tolerance alone would leak light through thin occluders.
        if (t > solidDistance + EmitterTolerance(controlledEmitter) &&
            (!controlledEmitter || !(materialFlags & 4u) || !coverOwner ||
             instanceMeta.Load(query.CandidateInstanceID() * MetaStride + MetaDamage) != coverOwner)) continue;
        if (inspect) InterlockedOr(workList[report + 1u], channelMask);
        float strength = asfloat(meta.w);
        const uint tri = query.CandidatePrimitiveIndex();
        const float2 bary = query.CandidateTriangleBarycentrics();
        const float3 weights = float3(1.0 - bary.x - bary.y, bary.x, bary.y);
        const bool additive = (materialFlags & 128u) != 0u || (offsets.w & 0x8000u) != 0u;
        uint base = 0u;
        if (controlledEmitter)
        {
            const uint table = family >> 24u;
            if (table == 0u || table > 64u) continue;
            base = (table - 1u) * 4u;
            // One control table can drive several materials with individual gains.
            if (strength < 0.0) strength = dimmers[base + 3u].w;
            if (strength <= 0.0) { animatedHit = 1u; continue; }
        }
        const uint3 color = offsets.y ? surfaceUvs.Load3(offsets.y * 4u + tri * 12u) : uint3(0xffffffffu, 0xffffffffu, 0xffffffffu);
        float4 vertex = EmitterVertexColour(color,weights);
        if (controlledEmitter)
        {
            // Apply channel gain per vertex before interpolation. Vertex
            // alpha carries the channel index and does not attenuate emission.
            const uint channel = color.x >> 24u;
            const bool singleChannel = channel < 15u && all((color.yz >> 24u) == channel);
            animatedHit = MergeEmissionTag(animatedHit, singleChannel ? FirstControlTag + base * 4u + channel : 1u);
            if (singleChannel)
                vertex.rgb *= dimmers[base + (channel >> 2u)][channel & 3u];
            else
                vertex.rgb = ControlledTriangle(color,weights,base);
            // Black additive layers cannot obscure anything. Retain the
            // texture alpha of non-additive layers even when unlit.
            if (additive && !any(vertex.rgb > 0.0)) continue;
            if (inspect) InterlockedOr(workList[report + 2u], channelMask);
        }
        float2 coord = SurfaceUV(offsets.x,tri,weights);
        float uvArea = 1.0;
        if (!controlledEmitter && !solidBand)
        {
            bool animated;
            coord = EmissionUV(offsets.w, coord, strength, animated, uvArea);
            if (animated) animatedHit = 1u;
        }
        if (materialFlags & 128u)
        {
            if (nightChanged) animatedHit = 1u;
            strength *= nightEmission;
        }
        if (strength <= 0.0) continue;
        float3 bandColour = 1.0;
        if (banded)
        {
            EmissionBand band = emissionBands[bandId-1u];
            float2 centre = SurfaceUV(offsets.x,tri,float3(1,1,1)/3.0);
            float at = dot(centre,band.axis);
            bool enabled = at >= band.lower && at < band.upper;
            uint tag = FirstBandTag + (bandId-1u)*32u + (band.revision & 15u)*2u + uint(enabled);
            animatedHit = MergeEmissionTag(animatedHit,tag);
            if (!enabled) continue;
            bandColour = band.solidColour;
        }
        // Sample colour and coverage at the same mip before compositing.
        // Leave discrete bands and individually controlled apertures intact.
        float4 texel;
        if (solidBand) texel = float4(bandColour, 1.0);
        else
        {
            float lod = 0.0;
            if (!controlledEmitter && !banded)
                lod = ProjectedTextureLod(meta.z,meta.x,UVWords(offsets.x),tri,query.CandidateObjectToWorld3x4(),ray.Direction,t,uvArea);
            texel = SampleTextureRGBALod(meta.z,coord,lod);
        }
        // Controlled emitters use texture coverage exclusively.
        const float alpha = EmitterAlpha(controlledEmitter,offsets.w,texel.a,vertex.a);
        float3 emitted = texel.rgb * vertex.rgb * (strength * alpha);
        if (alpha <= 1.0 / 255.0 || (additive && RadiancePeak(emitted) <= 0.0)) continue;
        if (inspect) InterlockedOr(workList[report + 3u], channelMask);
        uint insert = min(hits.count, 3u);
        [loop]
        while (insert > 0u)
        {
            if (t >= hits.depths[insert - 1u]) break;
            hits.depths[insert] = hits.depths[insert - 1u];
            hits.layers[insert] = hits.layers[insert - 1u];
            --insert;
        }
        hits.depths[insert] = t;
        hits.controlled = InsertControlBit(hits.controlled,insert,controlledEmitter);
        if (lighting)
        {
            // The projected solid angle already supplies distance falloff. Keep the
            // radiance of bright additive signs up to the reflection HDR ceiling.
            if (offsets.w & 0x8000u)
                emitted = LimitRadiance(emitted, 8.0) * (1.0 - smoothstep(12.0, 16.0, t));
            else
                emitted = LimitRadiance(emitted, 3.0) * (0.5 / (1.0 + 0.05 * t*t));
        }
        // Preserve occlusion and layer order when isolating native lenses.
        if (!lighting && debugView == 7u && !controlledEmitter) emitted = 0.0;
        hits.layers[insert] = float4(emitted, additive ? 1.0 : 1.0 - saturate(alpha));
        hits.count = min(hits.count + 1u, 4u);
    }
    return hits;
}

float3 PaneTransmission(RayDesc ray, float limit, uint mask);

static const float EmitterReach = 16.0;

// Keep one visibility query for the entire stack. Only layers within
// the cosine ray's range participate in the balance heuristic.
float4 TraceMeshLighting(RayDesc ray, float solidDistance, out float firstDistance, bool guided,
    float cosineReach, out float3 guideOnly)
{
    guideOnly = 0.0;
    uint unused;
    EmissionHits hits = GatherEmission(ray,solidDistance,unused,true,0u,false);
    firstDistance = -1.0;
    if (hits.count == 0u) return float4(0,0,0,1);
    float blocker = ray.TMax;
    if (guided)
    {
        ray.TMax = hits.depths[hits.count-1u];
        if (hits.depths[0] > ray.TMax) return float4(0,0,0,1);
        // A single guide needs only a yes/no visibility test up to the
        // overlay tolerance. Keep nearest-hit ordering for layered signs.
        const bool single = hits.count == 1u;
        RayDesc visibility = ray;
        if (single)
        {
            if (!any(hits.layers[0].rgb > 0.0))
            {
                CountEvent(78);
                return float4(0,0,0,1);
            }
            visibility.TMax = SingleEmitterLimit(ray.TMax,(hits.controlled & 1u) != 0u);
        }
        if (visibility.TMax >= visibility.TMin)
        {
            float solidT;
            CountEvent(32);
            if (single) CountEvent(77);
            if (TraceDistance(visibility,solidT,false,single ? RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH : RAY_FLAG_NONE))
            {
                if (single)
                {
                    CountEvent(79);
                    return float4(0,0,0,1);
                }
                blocker = solidT;
            }
        }
    }
    float4 result = float4(0,0,0,1);
    float3 transmission = 1.0;
    [loop]
    for (uint i=0u; i<hits.count && result.a > 0.0; ++i)
    {
        float t = hits.depths[i];
        if (t > ray.TMax || t > blocker + 0.03) break;
        // A controlled layer can fail the tighter test while a sign
        // immediately behind it still falls within the overlay tolerance.
        if (guided && t > blocker + EmitterTolerance((hits.controlled & (1u<<i)) != 0u))
        {
            continue;
        }
        if (firstDistance < 0.0) firstDistance = t;
        if (guided && t > ray.TMin)
        {
            transmission *= PaneTransmission(ray,t,8u | StorefrontMask);
            ray.TMin = asfloat(asuint(t)+1u);
        }
        float3 rgb = result.a * transmission * hits.layers[i].rgb;
        if (EmitterOverlap(t,cosineReach)) result.rgb += rgb;
        else
        {
            guideOnly += rgb;
        }
        result.a *= hits.layers[i].a;
    }
    return result;
}

float4 TraceLightingEmission(RayDesc ray, float solidDistance, out float firstDistance, bool guided)
{
    float3 unused;
    return TraceMeshLighting(ray,solidDistance,firstDistance,guided,ray.TMax,unused);
}

// A deferred light illuminates surfaces but has no triangles of its own.
// Return its radiance and intersection distance. Zero distance means no hit.
float4 TraceAperture(RayDesc ray, float solidDistance, out uint dynamicEmission)
{
    dynamicEmission = 0u;
    if (lightCount == 0u || lampIndices[0].x == 0xffffffffu) return 0.0;

    const float2 start = (ray.Origin.xy - gridOrigin.xy) / 24.0;
    int2 cell = int2(floor(start));
    const int2 stepCell = int2(ray.Direction.x >= 0.0 ? 1 : -1, ray.Direction.y >= 0.0 ? 1 : -1);
    const float2 stride = 24.0 / max(abs(ray.Direction.xy), 1e-7);
    float2 boundary = (0.5 + float2(stepCell) * (0.5 - frac(start))) * stride;
    uint2 mask = 0u;
    [loop]
    for (uint k = 0; k < 32u && all(cell >= 0) && all(cell < 16); ++k)
    {
        const uint index = uint(cell.y * 16 + cell.x);
        const uint4 pair = lampMasks[index >> 1];
        mask |= (index & 1u) ? pair.zw : pair.xy;
        if (min(boundary.x, boundary.y) > solidDistance) break;
        if (boundary.x < boundary.y)
        {
            boundary.x += stride.x;
            cell.x += stepCell.x;
        }
        else
        {
            boundary.y += stride.y;
            cell.y += stepCell.y;
        }
    }

    float nearest = solidDistance;
    float3 glow = 0.0;
    [loop]
    while (any(mask != 0u))
    {
        const uint word = mask.x != 0u ? 0u : 1u;
        const uint bit = firstbitlow(mask[word]) + word * 32u;
        mask[word] &= mask[word] - 1u;
        const LocalLight lamp = lights[lampIndices[bit >> 2][bit & 3u]];
        const float facing = (lamp.flags & LightFlagSpot) ?
            smoothstep(-0.15, 0.50, -dot(ray.Direction, lamp.direction)) : 1.0;
        if (facing <= 0.0) continue;
        const float2 right = float2(lamp.direction.y, -lamp.direction.x);
        const float2 offset = right * (lamp.halfSpacing / max(length(right), 1e-4));
        const float radius = (lamp.flags & LightFlagVehicle) ? 0.13 : 0.19;
        [loop]
        for (int side = 1; side >= (lamp.halfSpacing > 0.0 ? -1 : 1); side -= 2)
        {
            const float3 delta = lamp.position + float3(offset * side, 0.0) - ray.Origin;
            const float t = dot(delta, ray.Direction);
            if (t <= ray.TMin || t - radius >= nearest) continue;
            const float3 d = delta - t * ray.Direction;
            const float d2 = dot(d,d);
            const float radius2 = radius * radius;
            if (d2 >= radius2) continue;
            const float front = t - sqrt(radius2 - d2);
            if (front < ray.TMin || front >= nearest) continue;
            nearest = front;
            dynamicEmission = (lamp.flags & LightFlagVehicle) ? 1u : FirstLampTag + bit;
            // Preserve hue under the reflection composite's per-channel HDR ceiling.
            glow = lamp.color * (facing * min(1.0, 8.0 / max(RadiancePeak(lamp.color), 1e-4)) *
                (1.0 - smoothstep(0.35, 1.0, d2 / radius2)));
        }
    }
    return nearest < solidDistance ? float4(glow,nearest) : 0.0;
}

// Keep the nearest two sprite hits exact. The remaining hits share a
// weighted layer so dense effects never require a pane query per particle.
static const float NoSprite = 1e30;

struct SpriteHit
{
    float t;
    float4 layer; // premultiplied RGB, remaining transmission
};

struct SpriteStack
{
    SpriteHit first, second;
    float tailDepth;
    float3 additive;
    float4 blended;
    float transmission;
    uint tag;
};

void KeepNearerSprite(inout SpriteHit slot, inout SpriteHit sampleHit)
{
    // Give coincident additive glows priority over alpha coverage. Break
    // colour ties consistently when the producer changes submission order.
    bool earlier = sampleHit.t < slot.t;
    if (sampleHit.t == slot.t)
    {
        float4 a = sampleHit.layer, b = slot.layer;
        earlier = a.w != b.w ? a.w > b.w : a.x != b.x ? a.x > b.x :
            a.y != b.y ? a.y > b.y : a.z > b.z;
    }
    if (earlier)
    {
        SpriteHit oldHit = slot;
        slot = sampleHit;
        sampleHit = oldHit;
    }
}

void InsertSprite(inout SpriteStack stack, float t, float3 rgb, float opacity, bool flash)
{
    if (opacity <= 0.0 && !any(rgb > 0.0)) return;
    stack.tag = flash ? SirenTag : max(stack.tag,1u);
    SpriteHit hit;
    hit.t = t;
    hit.layer = float4(rgb,1.0-opacity);
    KeepNearerSprite(stack.first,hit);
    if (hit.t == NoSprite) return;
    KeepNearerSprite(stack.second,hit);
    if (hit.t == NoSprite) return;
    stack.tailDepth = min(stack.tailDepth,hit.t);
    if (hit.layer.a == 1.0) stack.additive += hit.layer.rgb;
    else
    {
        stack.blended += float4(hit.layer.rgb,1.0-hit.layer.a);
        stack.transmission *= hit.layer.a;
    }
}

// Emission layers store premultiplied light and the remaining transmission.
// An additive glow fades to zero, an opaque source fades to the same air as
// the geometry. Preserve coverage so a fading lamp cannot reveal its back.
float4 InsetEmission(float4 layer, float t, float limit, float4 haze)
{
    if (haze.a >= 0.0)
        layer.rgb = lerp(haze.rgb*(1.0-layer.a),layer.rgb,InsetVisibility(t,limit,haze.a,true));
    return layer;
}

void SpriteGlow(SceneSprite s, RayDesc ray, float limit, float blocker, float3 shape, inout SpriteStack stack, float4 haze)
{
    float3 offset = s.position - ray.Origin;
    float centre = dot(offset,ray.Direction);
    bool flash = shape.z > 0.0;
    float t = centre - max(0.0,shape.z);
    bool planeHit = !flash && all(shape.xy > 0.001);
    if (!planeHit && (t <= ray.TMin || t >= min(limit,blocker))) return;
    float3 delta = offset - ray.Direction*centre;
    float falloff = saturate(1.0 - dot(delta,delta) / max(flash ? 1e-6 : 0.001,s.radius*s.radius));
    if (falloff <= 0.0) return;
    if (planeHit)
    {
        // A tilted billboard can straddle the blocker. Use its plane hit.
        float3 front=EyePosition()-s.position;
        if (dot(front,front)<0.001) return;
        front=normalize(front);
        float denom=dot(front,ray.Direction);
        if (abs(denom)<0.001) return;
        t=dot(front,offset)/denom;
        float3 right=normalize(cross(abs(front.z)<0.99 ? float3(0,0,1) : float3(0,1,0),front));
        float3 v=ray.Direction*t-offset;
        float2 coord=float2(dot(v,right),dot(v,cross(front,right)))/shape.xy;
        falloff=saturate(1.0-dot(coord,coord));
    }
    if (t <= ray.TMin || t >= min(limit,blocker) || falloff <= 0.0) return;
    float alpha = falloff*falloff*abs(s.opacity);
    float3 color = flash ? s.color : min(s.color,6.0);
    bool blended = s.opacity < 0.0;
    if (blended)
    {
        alpha = saturate(alpha*saturate((limit-t)/max(0.01,s.radius)));
        color = s.color;
        if (parity >= 21u)
        {
            float phase = 0.65 + 0.35 * saturate(dot(ray.Direction, sunDirection));
            float3 env = ambientColor * ambientScale + sunColor * sunIntensity * (0.45 * phase);
            color *= clamp(env, 0.15, 3.0);
        }
    }
    // Fade at the actual depth before the weighted tail collapses several sprites.
    float opacity = blended ? alpha : 0.0;
    float4 layer = InsetEmission(float4(color*alpha,1.0-opacity),t,ray.TMax,haze);
    InsertSprite(stack,t,layer.rgb,opacity,flash);
}

// Test the finite ray segment against up to eight spatial groups. Each
// group includes the complete footprint and the pulled-forward hit position.
uint2 LocalSpriteCandidates(RayDesc ray, float limit)
{
    if (limit <= ray.TMin) return 0u;
    float norm2 = dot(ray.Direction,ray.Direction);
    if (spriteSpheres[0].w < 0.0 || !(norm2 >= 0.99 && norm2 <= 1.01))
        return 0xffffffffu;
    float invNorm2 = rcp(norm2);
    uint2 mask = 0u;
    [loop] for (uint i=0u; i<(particleCount+7u)/8u; ++i)
    {
        float4 sphere = spriteSpheres[i];
        float3 delta = sphere.xyz-ray.Origin;
        float t = clamp(dot(delta,ray.Direction)*invNorm2,ray.TMin,limit);
        float3 residual = delta-ray.Direction*t;
        // Allow for projection and cancellation along long grazing rays.
        float radius = sphere.w+0.002+1e-5*(sphere.w+t);
        if (dot(residual,residual) > radius*radius) continue;
        uint4 pair = spriteGroups[i >> 1u];
        mask |= (i & 1u) ? pair.zw : pair.xy;
    }
    return mask;
}

SpriteStack GatherSprites(RayDesc ray, float solidDistance, float blocker, bool camera, float4 haze)
{
    SpriteStack stack = (SpriteStack)0;
    stack.first.t = stack.second.t = stack.tailDepth = NoSprite;
    stack.transmission = 1.0;
    if ((debugView && debugView != 6u) || (!particleCount && !distantCount)) return stack;
    uint localCount = min(particleCount,64u);
    bool grouped = particleCount > 8u && particleCount <= 64u && !(disabledOptimizations & DisableEmptySegments);
    uint2 candidates = 0u;
    [branch] if (grouped)
    {
        candidates = LocalSpriteCandidates(ray,min(solidDistance,blocker));
        localCount = min(localCount,countbits(candidates.x)+countbits(candidates.y));
    }
    [loop] for (uint j=0u; j<localCount; ++j)
    {
        uint idx = j;
        if (grouped)
        {
            uint word = candidates.x ? 0u : 1u;
            idx = word*32u+firstbitlow(candidates[word]);
            candidates[word] &= candidates[word]-1u;
        }
        SpriteGlow(particles[idx],ray,solidDistance,blocker,particleShape[idx].xyz,stack,haze);
    }

    // Distant proxies extend misses beyond the resident geometry.
    float2 offset = ray.Origin.xy - EyePosition().xy;
    if (distantCount && (solidDistance >= ray.TMax || solidDistance > 200.0) && dot(offset,offset) < 625.0 &&
        dot(ray.Direction.xy,ray.Direction.xy) > 0.01)
    {
        int sector = int(floor(atan2(ray.Direction.y,ray.Direction.x)*10.18591636));
        uint4 mask = farSectors[(sector+64)&63];
        if (camera) mask &= ~secondaryDistant;
        float limit = solidDistance >= ray.TMax ? 500.0 : min(500.0,solidDistance+0.5);
        [loop] for (uint k = 0; k < 4; ++k)
        {
            uint bits = mask[k];
            [loop] while (bits)
            {
                uint idx = k*32u + firstbitlow(bits);
                if (idx >= distantCount) break;
                bits &= bits-1u;
                SpriteGlow(farLights[idx],ray,limit,blocker,0.0,stack,haze);
            }
        }
    }
    return stack;
}

float4 SurfaceEmission(RayDesc ray, float solidDistance, out float firstDistance, out uint dynamicEmission,
    uint coverOwner, uint paneMask, bool mainReflection, bool skipLampSpheres,
    bool diffuseOnly, out float3 cosineOnly, float4 haze)
{
    cosineOnly = 0.0;
    dynamicEmission = 0u;
    firstDistance = -1.0;
    float4 aperture = 0.0;
    if (!skipLampSpheres && !diffuseOnly) aperture = TraceAperture(ray,solidDistance,dynamicEmission);
    bool lamp = aperture.w > 0.0;
    uint animated;
    EmissionHits hits = GatherEmission(ray,lamp ? aperture.w : solidDistance,animated,diffuseOnly,
        lamp ? 0u : coverOwner,mainReflection);
    if (animated) dynamicEmission = MergeEmissionTag(dynamicEmission,animated);
    if (debugView == 7u)
    {
        paneMask = 0u;
        aperture = 0.0;
    }

    // Only clip sprites behind opaque coverage. A transparent overlay or
    // an aperture behind a particle must never discard that particle.
    float blocker = aperture.w > 0.0 ? aperture.w : NoSprite;
    [unroll] for (uint i=0u; i<4u; ++i)
        if (i < hits.count && hits.layers[i].a == 0.0) blocker = min(blocker,hits.depths[i]);
    // Mesh radiance participates in diffuse transport. Billboard glows and
    // analytic light proxies represent a visible source only on glossy rays.
    SpriteStack sprites = (SpriteStack)0;
    sprites.first.t = NoSprite;
    // A distant proxy outside the inset range must not enter the sprite tail.
    if (haze.a >= 0.0) blocker = min(blocker,ray.TMax);
    if (!diffuseOnly) sprites = GatherSprites(ray,solidDistance,blocker,skipLampSpheres,haze);
    if (sprites.tag) dynamicEmission = sprites.tag;
    if (!sprites.tag)
    {
        if (!hits.count)
        {
            if (aperture.w <= 0.0) return float4(0,0,0,1);
            firstDistance = aperture.w;
            return InsetEmission(float4(aperture.rgb,0.0),firstDistance,ray.TMax,haze);
        }
        if (hits.layers[0].a == 0.0 || (hits.count == 1u && aperture.w <= 0.0))
        {
            firstDistance = hits.depths[0];
            if (diffuseOnly && !EmitterOverlap(firstDistance,EmitterReach))
            {
                cosineOnly = hits.layers[0].rgb;
                return float4(0,0,0,hits.layers[0].a);
            }
            return InsetEmission(hits.layers[0],firstDistance,ray.TMax,haze);
        }
    }
    float3 scatter = sprites.blended.rgb * ((1.0-sprites.transmission)/max(0.0001,sprites.blended.a));
    float4 tail = float4(sprites.additive*sprites.transmission+scatter,sprites.transmission);

    // Merge the two sorted sequences. Filter each distinct interval once
    // and share its accumulated tint with every source behind it.
    uint meshIndex = 0u;
    float3 tint = 1.0;
    float lastT = -1.0;
    float4 result = float4(0,0,0,1);
    // Four mesh surfaces, three sprite layers and the aperture.
    [loop] for (uint stepIndex=0u; stepIndex<8u && result.a > 0.0; ++stepIndex)
    {
        float t = meshIndex < hits.count ? hits.depths[min(meshIndex,3u)] : NoSprite;
        float4 layer;
        if (sprites.first.t < t)
        {
            t = sprites.first.t;
            layer = sprites.first.layer;
            sprites.first = sprites.second;
            sprites.second.t = sprites.tailDepth;
            sprites.second.layer = tail;
            sprites.tailDepth = NoSprite;
        }
        else if (meshIndex < hits.count)
        {
            layer = InsetEmission(hits.layers[meshIndex],t,ray.TMax,haze);
            ++meshIndex;
        }
        else
        {
            if (aperture.w <= 0.0) break;
            t = aperture.w;
            layer = InsetEmission(float4(aperture.rgb,0.0),t,ray.TMax,haze);
        }
        if (firstDistance < 0.0) firstDistance = t;
        else if (paneMask && t > lastT) tint *= BetweenEmitters(ray,lastT,t,paneMask);
        float3 rgb = result.a * tint * layer.rgb;
        if (diffuseOnly && !EmitterOverlap(t,EmitterReach))
        {
            cosineOnly += rgb;
        }
        else result.rgb += rgb;
        result.a *= layer.a;
        lastT = t;
    }
    return result;
}

float4 ReflectionEmission(RayDesc ray, float solidDistance, out float firstDistance, out uint dynamicEmission,
    uint coverOwner, uint paneMask, bool mainReflection = false, bool skipLampSpheres = false,
    float4 haze = float4(0,0,0,-1))
{
    float3 unused;
    return SurfaceEmission(ray,solidDistance,firstDistance,dynamicEmission,coverOwner,paneMask,
        mainReflection,skipLampSpheres,false,unused,haze);
}
