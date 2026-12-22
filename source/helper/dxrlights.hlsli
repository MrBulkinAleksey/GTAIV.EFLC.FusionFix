// Use the same directional energy correction in direct evaluation and
// in the importance-sampled continuation of the corresponding GGX lobe.
float3 GgxEnergy(float3 f0, float roughness, float nv)
{
    float ess = saturate(1.0 - roughness * (0.28 + 0.45 * (1.0 - nv) * (1.0 - nv)));
    return 1.0 + f0 * (rcp(max(ess, 0.35)) - 1.0) * (0.65 * roughness);
}

// GGX highlight with height-correlated Smith visibility and Schlick Fresnel (from FEAR rt_trace.hlsl)
float3 GgxHighlight(float3 normal, float3 view, float3 toLight, float3 f0, float roughness)
{
    const float3 l = normalize(toLight);
    const float3 h = normalize(l + view);
    const float nl = saturate(dot(normal, l));
    const float nv = saturate(dot(normal, view));
    if (nl <= 0.0 || nv <= 0.0) return 0.0;
    const float nh = saturate(dot(normal, h));
    const float vh = saturate(dot(view, h));
    const float a = GgxAlpha(roughness);
    const float a2 = a * a;
    const float d = GgxDistribution(a2,nh);
    const float vis = 0.5 / (nl*GgxSmithRoot(a2,nv)+nv*GgxSmithRoot(a2,nl));
    const float3 fresnel = f0 + (1.0 - f0) * pow(1.0 - vh, 5.0);
    return min(d * vis, 32.0) * fresnel * GgxEnergy(f0,roughness,nv) * nl;
}

// A dielectric film over the base material. Each crossing removes the
// reflected energy from the base layer, including at grazing angles.
float CoatFresnel(HitInfo hit, float cosine)
{
    // Below unity the weight is fractional coverage. Above unity raise
    // normal-incidence reflectance while retaining the grazing limit.
    float f0 = 0.04*max(1.0,hit.coatStrength);
    return saturate(hit.coatStrength)*lerp(f0,1.0,pow(1.0-saturate(cosine),5.0));
}
float CoatRoughness(HitInfo hit)
{
    if (hit.coatCode) return max(0.035,float(hit.coatCode-1u)/30.0);
    return clamp(0.025+hit.roughness*0.18,0.035,0.16);
}
float SpecularRoughness(HitInfo hit)
{
    if (!(hit.family & 2048u)) return hit.roughness;
    return lerp(hit.roughness,min(hit.roughness,CoatRoughness(hit)),saturate(hit.coatStrength));
}
float CoatTransmission(HitInfo hit, float3 n, float3 view, float3 l)
{
    if (!(hit.family & 2048u)) return 1.0;
    return (1.0-CoatFresnel(hit,dot(n,view)))*(1.0-CoatFresnel(hit,dot(n,l)));
}
float3 ClearcoatLobe(HitInfo hit, float3 view, float3 toLight)
{
    if (!(hit.family & 2048u)) return 0.0;
    float f0 = 0.04*max(1.0,hit.coatStrength);
    return saturate(hit.coatStrength)*GgxHighlight(hit.worldNormal,view,toLight,f0.xxx,CoatRoughness(hit));
}

// Subsurface scattering wrap + rim bleed for skin materials (hit.family & 1).
float3 SkinSubsurface(float3 normal, float3 viewDir, float3 lightDir, float3 lightRad, float3 albedo)
{
    const float nl = dot(normal, lightDir);
    const float bleed = smoothstep(-0.35, 0.25, nl) * (1.0 - smoothstep(0.0, 0.55, nl));
    const float rim = pow(saturate(dot(-lightDir, viewDir)), 3.0) * (1.0 - saturate(abs(dot(normal, viewDir))));
    return albedo * lightRad * (bleed * float3(0.42, 0.14, 0.08) + rim * float3(0.28, 0.08, 0.04));
}

// Only aggregate uses world cells. Smooth finishes without flakes get no granular lobe.
float MicroGlint(float3 worldPos, float3 normal, float3 viewDir, float3 lightDir, uint family, uint flakes)
{
    const bool isRoad = (family & 8388608u) != 0u;
    if (!isRoad && !flakes) return 0.0;
    const float dist = length(worldPos - eyePosition.xyz);
    const float fade = 1.0 - smoothstep(8.0, 45.0, dist);
    if (fade <= 0.001) return 0.0;
    const float nl = dot(normal, lightDir);
    if (nl <= 0.05) return 0.0;
    if (flakes)
    {
        float3 hv = lightDir+viewDir;
        float nh = saturate(dot(normal,hv)*rsqrt(max(dot(hv,hv),1e-6)));
        return float(flakes-1u)*nl*(0.035+0.32*pow(nh,36.0));
    }
    const float freq = 28.0;
    const int3 cell = int3(floor(worldPos * freq));
    const uint h = Hash(asuint(cell.x) ^ Hash(asuint(cell.y) ^ Hash(asuint(cell.z) + 0x9e3779b9u)));
    const float3 j = float3(h & 1023u, (h >> 10u) & 1023u, (h >> 20u) & 1023u) * (1.0 / 511.5) - 1.0;
    const float3 microN = normalize(normal + j * (0.28));
    const float3 halfVec = normalize(lightDir + viewDir);
    const float sparkle = pow(saturate(dot(microN, halfVec)), 96.0);
    const float gain = lerp(0.18, 0.95, saturate(surfaceWetness.x));
    return sparkle * fade * gain * saturate(nl * 2.0);
}

struct NeeTriangle
{
    float3 p; float gain;
    float3 u; float area;
    float3 v; float radius;
};

StructuredBuffer<NeeTriangle> neeTriangles : register(t32);

// Surface and volume sampling use the same grid and proposal geometry.
// Each pass applies its own distance and receiver-facing tests.
uint4 EmitterProposals(float2 position)
{
    int2 cell = int2(floor((position - gridOrigin.xy - 64.0) / 8.0));
    if (any(cell < 0) || any(cell >= 32)) return 0u;
    return neeCells[cell.y * 32 + cell.x];
}

float3 EmitterOffset(NeeTriangle tri, float3 origin)
{
    return tri.p - origin + (tri.u + tri.v) * (tri.radius < 0.0 ? 0.5 : 1.0/3.0);
}

float ProjectedEmitterArea(NeeTriangle tri, float3 delta, float inverseDistance)
{
    const float fraction = tri.radius < 0.0 ? 1.0 : 0.5;
    return fraction * abs(dot(cross(tri.u,tri.v),delta)) * inverseDistance;
}

// Eight lamp words and two opaque triangle hints per cluster. RebuiltLight
// is shared by reflections and diffuse hits. Never cache view-dependent RGB.
RWStructuredBuffer<uint> sharedLightGrid : register(u31);

uint ClusterBase(uint3 cell)
{
    return 10u * (cell.x + 32u * (cell.y + 32u * cell.z));
}

float3 ClusterOrigin()
{
    return float3(gridOrigin.xy,ClusterHeight(eyePosition.z) - 32.0);
}

float3 FineClusterOrigin()
{
    return float3(gridOrigin.xy + 180.0,ClusterHeight(eyePosition.z) - 8.0);
}

// Only surface lighting uses this grid. Keep the range in sync with
// the CPU cell and fog slab bounds, including the host falloff curve.
bool ReachesCluster(uint i, float3 center, float3 extent)
{
    // A paired beam can reach the receiver from either aperture.
    extent.xy += abs(lights[i].halfSpacing);
    float3 d = max(0.0,abs(lights[i].position-center)-extent);
    float inv = lights[i].inverseRadius;
    const uint kind = lights[i].flags;
    const bool refine = !(qualityFlags & DisableClusterCulling);
    const float limit = LightRangeSquared(kind,refine,(passOptions.w & QuarticLights) != 0u);
    const float nearestSq = dot(d,d);
    if (nearestSq*inv*inv > limit) return false;
    // The largest axial projection and shortest distance bound the
    // cosine everywhere inside the expanded box. Use the same cone as shading.
    if (ClusterUsesCone(kind,lights[i].pad.x,lights[i].outerCos,refine))
    {
        float3 axis = lights[i].direction;
        float axial = dot(center-lights[i].position,axis) + dot(abs(axis),extent) + 0.002;
        if (axial < 0.0 || axial*axial < nearestSq * lights[i].outerCos * lights[i].outerCos) return false;
    }
    return true;
}

// The inner 48 m spans the entire camera tile and a 12 m border.
// Its 1.5 m cells divide each 24 m light mask exactly. Keep the same
// submission/tree order and conservative falloff tests at both resolutions.
uint ClusterTile(uint3 cell)
{
    uint2 xy = cell.z >= 8u ? (cell.xy+120u)/16u : cell.xy/2u;
    return xy.y*16u+xy.x;
}

float3 ClusterCenter(uint3 cell)
{
    if (cell.z < 8u) return ClusterOrigin() + (float3(cell)+0.5)*float3(12,12,8);
    return FineClusterOrigin() +
        (float3(cell.xy,cell.z-8u)+0.5)*float3(1.5,1.5,2.0);
}

float3 ClusterExtent(uint3 cell)
{
    return cell.z < 8u ? float3(6.02,6.02,4.02) : float3(0.77,0.77,1.02);
}

uint ShadowMask(uint word, bool tree)
{
    return primaryShadowMasks[(tree ? 2u : 0u) + (word >> 2u)][word & 3u];
}

uint CoarseLightWords(uint cell)
{
    // A single mask is already cheaper than looking up its occupancy.
    if (lightCount <= 32u) return lightCount ? 1u : 0u;
    return UnpackLightWords(cellLightWords[cell >> 4u][(cell >> 2u) & 3u],cell);
}

uint ClusterLightMask(uint3 cell, uint word)
{
    uint mask = 0u;
    if (word*32u < lightCount)
    {
        uint coarse = ClusterTile(cell) * 2u;
        uint bits = lightMasks[coarse + (word >> 2u)][word & 3u];
        float3 center = ClusterCenter(cell);
        [loop]
        while (bits)
        {
            uint bit = firstbitlow(bits);
            bits &= bits-1u;
            uint i = word*32u + bit;
            if (i >= lightCount) break;
            if (!ReachesCluster(i,center,ClusterExtent(cell))) continue;
            mask |= 1u << bit;
        }
    }
    return mask;
}

bool DenseLightCell(uint key)
{
    return (denseLightCells[key >> 7u][(key >> 5u) & 3u] & (1u << (key & 31u))) != 0u;
}

// Both headers select nonempty lamp words. Dense bits address positions
// in depth-first tree order, sparse bits address submission indices.
static const uint ClusterHeaders = 32u*32u*16u*10u;
// Four extra words per cluster form a world-aligned 64 x 64 x 8
// ring of 4 m cells. Aliases only replace hints, never visibility.
static const uint SunHints = 32u*32u*16u*11u;
uint SunHintIndex(float3 origin)
{
    uint3 xyz = uint3(int3(floor(origin / 4.0))) & uint3(63,63,7);
    return SunHints + xyz.x + 64u*(xyz.y + 64u*xyz.z);
}
static const uint DenseCluster = 0x80000000u;

uint ClusterLeafMask(float3 center, float3 extent, uint firstLeaf)
{
    uint mask = 0u;
    [loop]
    for (uint bit = 0u; bit < 32u; ++bit)
    {
        uint node = 64u + firstLeaf + bit;
        float4 low = lightNodes[2u * node];
        float4 high = lightNodes[2u * node + 1u];
        // The CPU box already includes paired apertures. Use the same
        // padded cell as the individual light tests at either resolution.
        float3 d = max(0.0, max(low.xyz - center, center - high.xyz) - extent);
        if (low.w > 0.0 && dot(d,d) * high.w * high.w <= 1.0001)
            mask |= 1u << bit;
    }
    return mask;
}

[numthreads(8,8,1)]
void BuildLightGrid(uint3 id : SV_DispatchThreadID)
{
    if (gridState != 2u && id.z < 8u && !(qualityFlags & DisableWorldBlockers))
    {
        uint at = SunHints + 4u*(id.x + 32u*(id.y + 32u*id.z));
        [unroll] for (uint j = 0; j < 4u; ++j) sharedLightGrid[at+j] = 0u;
    }
    if (disabledOptimizations & DisableSparseLights)
    {
        uint word = id.z & 7u;
        uint3 cell = uint3(id.xy, id.z >> 3u);
        uint base = ClusterBase(cell);
        if (gridState != 2u && word < 2u) sharedLightGrid[base+8u+word] = 0u;
        sharedLightGrid[base+word] = ClusterLightMask(cell,word);
        return;
    }

    uint base = ClusterBase(id);
    if (gridState != 2u)
    {
        sharedLightGrid[base+8u] = 0u;
        sharedLightGrid[base+9u] = 0u;
    }
    if (passOptions.z && DenseLightCell(ClusterTile(id)))
    {
        float3 center = ClusterCenter(id);
        const float3 extent = ClusterExtent(id);
        // Expand each surviving leaf once per cluster. Preserve tree order
        // for reservoir sampling and never touch the two shadow hints.
        uint header = DenseCluster;
        uint word = 0u, mask = 0u;
        [unroll] for (uint halfIndex = 0u; halfIndex < 2u; ++halfIndex)
        {
            uint leaves = ClusterLeafMask(center,extent,halfIndex * 32u);
            [loop] while (leaves)
            {
                uint leaf = firstbitlow(leaves) + halfIndex * 32u;
                leaves &= leaves - 1u;
                uint end = (leaf + 1u) * lightCount / 64u;
                [loop] for (uint j = leaf * lightCount / 64u; j < end; ++j)
                {
                    uint i = lightOrder[j >> 2u][j & 3u];
                    if (!ReachesCluster(i,center,extent)) continue;
                    if ((j >> 5u) != word)
                    {
                        if (mask)
                        {
                            header |= ClusterWordFlags(word,mask,ShadowMask(word,true));
                            sharedLightGrid[base+word] = mask;
                        }
                        word = j >> 5u;
                        mask = 0u;
                    }
                    mask |= 1u << (j & 31u);
                }
            }
        }
        if (mask)
        {
            header |= ClusterWordFlags(word,mask,ShadowMask(word,true));
            sharedLightGrid[base+word] = mask;
        }
        sharedLightGrid[ClusterHeaders+base/10u] = header;
        return;
    }
    uint words = 0u;
    uint pending = CoarseLightWords(ClusterTile(id));
    [loop]
    while (pending)
    {
        uint w = firstbitlow(pending);
        pending &= pending - 1u;
        uint mask = ClusterLightMask(id,w);
        if (!mask) continue;
        words |= ClusterWordFlags(w,mask,ShadowMask(w,false));
        sharedLightGrid[base+w] = mask;
    }
    sharedLightGrid[ClusterHeaders+base/10u] = words;
}

uint ClusterOffset(float3 pos)
{
    if (!gridState) return 0u;
    int3 cell = int3(floor((pos-ClusterOrigin())/float3(12,12,8)));
    if (any(cell < 0) || any(cell >= int3(32,32,8))) return 0u;
    return ClusterBase(uint3(cell))+1u;
}

bool OccludesSegment(uint key, float3 origin, float3 dir, float limit, float minT, out bool building);

bool SecondaryShadow(float3 origin, float3 dir, float limit, uint kind, bool probePass, float minT = ShadowRayMin)
{
    if (limit <= minT) return false;
    // Probes may run before the direct queue has populated sharedLightGrid.
    bool unusedBuilding;
    uint unusedKey;
#ifdef DXR_DIRECT_TRACE
    return QueryBlocker(origin,dir,limit,unusedBuilding,unusedKey,minT);
#else
    if (probePass) return QueryBlocker(origin,dir,limit,unusedBuilding,unusedKey,minT);
    uint offset = ClusterOffset(origin);
    uint slot = offset+7u+kind;
    uint key;
    if (offset)
    {
        CountEvent(50);
        InterlockedOr(sharedLightGrid[slot],0u,key);
        // Hints may come from another pass or frame. Test the current
        // transform, opaque face and both endpoints before accepting one.
        if (OccludesSegment(key,origin,dir,limit,minT,unusedBuilding))
        {
            CountEvent(51);
            return true;
        }
    }
    // Keep a single inline ray query for both grid hits and misses.
    bool building;
    bool blocked = QueryBlocker(origin,dir,limit,building,key,minT);
    if (offset && key) InterlockedExchange(sharedLightGrid[slot],key,offset);
    return blocked;
#endif
}

struct LightIterator
{
    uint cluster;
    uint pendingWords;
    uint cellBase;
    uint remaining;
    uint word;
    bool inGrid;
    bool tree;
    uint node;
    float3 position;
};

bool HasPrimaryLamp(LightIterator iter)
{
    if (!iter.inGrid || (disabledOptimizations & DisableSparseLights)) return true;
    const uint cell = iter.cellBase >> 1u;
    return (primaryShadowCells[cell >> 7u][(cell >> 5u) & 3u] & (1u << (cell & 31u))) != 0u;
}

LightIterator LocateLights(float3 worldPos)
{
    const int2 cell = int2(floor((worldPos.xy - gridOrigin.xy) / 24.0));
    LightIterator iter = (LightIterator)0;
    iter.inGrid = all(cell >= 0) && all(cell < 16);
    iter.cellBase = uint(clamp(cell.y, 0, 15) * 16 + clamp(cell.x, 0, 15)) * 2u;
    uint key = iter.cellBase / 2u;
    iter.tree = passOptions.z && (!iter.inGrid || DenseLightCell(key));
    iter.node = 1;
    iter.position = worldPos;
    return iter;
}

// Probes can run before the shared grid is ready. The coarse masks and
// their word lists are immutable for the whole submission on both queues.
LightIterator CoarseLights(LightIterator iter)
{
    if (iter.inGrid && !iter.tree && !(disabledOptimizations & DisableSparseLights))
        iter.pendingWords = CoarseLightWords(iter.cellBase >> 1u);
    else
        iter.pendingWords = AllLightWords(lightCount);
    return iter;
}

LightIterator BeginLights(float3 worldPos)
{
    return CoarseLights(LocateLights(worldPos));
}

LightIterator BeginSurfaceLights(float3 pos, bool primary = false)
{
    LightIterator iter = LocateLights(pos);
    bool legacy = (disabledOptimizations & DisableSparseLights) != 0u;
    if (!iter.inGrid || (legacy && (primary || iter.tree))) return CoarseLights(iter);
    uint offset = ClusterOffset(pos);
    if (!offset) return CoarseLights(iter);
    if (!legacy && lightCount >= 16u)
    {
        float3 relative = pos - FineClusterOrigin();
        int3 fine = int3(floor(relative/float3(1.5,1.5,2.0)));
        if (all(fine >= 0) && all(fine < int3(32,32,8)))
            offset = ClusterBase(uint3(fine.xy,fine.z+8))+1u;
    }
    uint base = offset - 1u;
    if (legacy)
        iter.pendingWords = AllLightWords(lightCount);
    else
    {
        uint header = sharedLightGrid[ClusterHeaders+base/10u];
        // Fall back to the original iterator if the two grid resolutions
        // rounded to different cell types at a boundary.
        if (iter.tree != ((header & DenseCluster) != 0u)) return CoarseLights(iter);
        iter.pendingWords = ClusterWords(header,primary);
    }
    iter.cluster = offset;
    return iter;
}

// Stackless depth-first walk. Skip a subtree only when even the nearest
// point, brightest lamp and longest reach cannot meet the requested power.
// Normal lighting asks for every nonzero light. Fog can tighten the cutoff.
bool NextLight(inout LightIterator iter, out uint index, float threshold = 0.0, uint fogSlice = 9u, bool primary = false, uint fogStep = 0u)
{
    index = 0u;
    if (iter.tree && !iter.cluster)
    {
        [loop]
        while (!iter.remaining)
        {
            uint node = iter.node;
            if (!node) return false;
            float4 low = lightNodes[2u * node];
            float4 high = lightNodes[2u * node + 1u];
            float3 delta = max(0.0, max(low.xyz - iter.position, iter.position - high.xyz));
            float range = saturate(1.0 - dot(delta,delta) * high.w * high.w);
            bool visit = low.w * range * range > threshold;
            if (visit && node < 64u)
            {
                iter.node = 2u * node;
                continue;
            }
            // Climb past completed right children to the next sibling.
            uint ancestor = node >> firstbitlow(~node);
            iter.node = ancestor == 0u ? 0u : ancestor + 1u;
            if (visit)
            {
                uint leaf = node - 64u;
                iter.word = leaf * lightCount / 64u;
                iter.remaining = (leaf + 1u) * lightCount / 64u - iter.word;
            }
        }
        uint offset = iter.word++;
        --iter.remaining;
        index = lightOrder[offset >> 2u][offset & 3u];
        return true;
    }
    [loop]
    while (iter.remaining == 0u)
    {
        if (!iter.pendingWords) return false;
        iter.word = firstbitlow(iter.pendingWords);
        iter.pendingWords &= iter.pendingWords-1u;
        if (iter.cluster)
            iter.remaining = sharedLightGrid[iter.cluster-1u+iter.word];
        else if (iter.inGrid)
        {
            iter.remaining = lightMasks[iter.cellBase + (iter.word >> 2u)][iter.word & 3u];
            if (fogSlice < 9u)
                iter.remaining &= fogHeightMasks[2u*fogSlice + (iter.word >> 2u)][iter.word & 3u];
        }
        else
            iter.remaining = 0xffffffffu;
        if (fogStep)
            iter.remaining &= fogDepthMasks[2u*(fogStep-1u)+(iter.word >> 2u)][iter.word & 3u];
        if (primary) iter.remaining &= ShadowMask(iter.word,iter.tree);
    }
    index = iter.word * 32u + firstbitlow(iter.remaining);
    iter.remaining &= iter.remaining - 1u;
    if (iter.tree) index = lightOrder[index >> 2u][index & 3u];
    return index < lightCount;
}



float RangeAttenuation(LocalLight light, float range)
{
    return DirectRangeWeight(light.flags,range,(passOptions.w & QuarticLights) != 0u);
}

// deferred_lighting PS11/12, with the cone factor equal to one for point fills.
// Share the same lobe between rebuilt surfaces and native HDR shadow removal.
float PointFillAttenuation(float range, float cosine)
{
    return ClippedFillWeight(saturate(range),cosine,1.25);
}

float FillPower(LocalLight light, float range, float cosine, float3 dir)
{
    if (UsesSpotCone(light.flags,light.pad.x))
        return ClippedFillWeight(range,cosine,light.pad.x) *
            SpotConeWeight(dot(-dir,light.direction),light.outerCos,light.innerCos);
    if (light.flags & (LightFlagWrappedFill | LightFlagSpot))
    {
        float wrap = saturate(cosine * 0.5 + 0.5);
        return RangeAttenuation(light,range) * wrap * wrap * 0.5;
    }
    return PointFillAttenuation(range,cosine);
}

float SpotAttenuation(LocalLight light, float3 dir)
{
    const float cosAngle = dot(-dir, light.direction);
    if (cosAngle <= light.outerCos) return 0.0;
    float spot = SpotConeWeight(cosAngle,light.outerCos,light.innerCos);
    // A projected cutoff needs a well-defined horizontal axis.
    if ((light.flags & LightFlagAsymmetricBeam) && abs(light.direction.z) < 0.7)
    {
        float3 right = normalize(cross(light.direction, float3(0, 0, 1)));
        float3 up = cross(right, light.direction);
        float lx = dot(-dir, right);
        float ly = dot(-dir, up);
        float cutoff = smoothstep(0.14 + max(0.0, lx) * 0.18, -0.02, ly);
        float lobeSum = exp(-18.0 * ((lx - 0.12) * (lx - 0.12) + (ly + 0.05) * (ly + 0.05))) +
                        exp(-18.0 * ((lx + 0.12) * (lx + 0.12) + (ly + 0.05) * (ly + 0.05)));
        spot *= BeamWeight(cutoff,lobeSum);
    }
    return spot;
}

float DirectAttenuation(LocalLight light, float3 normal, float3 dir, float attenDist)
{
    const float nl = dot(normal, dir);
    if (nl <= 0.0) return 0.0;
    if (light.flags & LightFlagSpot) attenDist *= SpotAttenuation(light,dir);
    return attenDist * nl;
}

float3 WeightGuide(float3 pairedLight, float3 guideOnly, float cosine, float density, bool companion)
{
    return pairedLight*GuideFactor(cosine,density,companion,false) + guideOnly*GuideFactor(cosine,density,false);
}

bool KeepGuide(float importance, inout uint state, out float survival, uint tile = GuideTiles)
{
    float pressure = budgetPressure;
    if (tile < GuideTiles && importance < 0.08)
    {
        // Sample attempts sparsely to bound atomic traffic. A useful guide
        // restores full rate next frame, even when its attempt was not counted.
        if ((state & 31u) == 0u) InterlockedOr(workList[GUIDE_OBSERVATIONS + tile],1u);
        pressure = max(pressure, float(workList[GUIDE_AGES + tile]) * 0.125);
    }
    survival = GuideSurvival(importance,pressure);
    if (survival >= 1.0) return true;
    if (Random(state) < survival) return true;
    CountEvent(69);
    return false;
}

// Project the most important nearby emitter onto a rectangle perpendicular to the
// receiver-to-centre direction. This proposal never substitutes for the actual mesh.
float3 SampleSignBounds(float3 origin, float3 n, float3 diffuseDir, inout uint state, out float diffuseWeight,
    bool needWeight, out float best, out float density)
{
    best = density = 0.0;
    diffuseWeight = 1.0;
    int2 cell = int2(floor((origin.xy - gridOrigin.xy) / 24.0));
    if (any(cell < 0) || any(cell >= 16)) return 0.0;
    uint index = cell.y * 16 + cell.x;
    uint mask = signMasks[index >> 2u][index & 3u];
    uint selected = 0u;
    [loop]
    while (mask != 0u)
    {
        uint j = firstbitlow(mask);
        mask &= mask - 1u;
        float3 delta = signCenters[j].xyz - origin;
        float r = signCenters[j].w;
        float d2 = dot(delta, delta);
        if (d2 < 0.04 || d2 > (EmitterReach + r) * (EmitterReach + r)) continue;
        float projected = saturate((dot(delta,n) + r) * rsqrt(d2));
        float score = projected * signExtents[j].w * r*r / (d2 + r*r);
        if (score > best) { best = score; selected = j; }
    }
    if (best <= 0.0005) return 0.0;

    float3 axis = signCenters[selected].xyz - origin;
    float dist = length(axis);
    axis /= dist;
    float3 u = normalize(cross(abs(axis.z) < 0.95 ? float3(0,0,1) : float3(0,1,0), axis));
    float3 v = cross(axis, u);
    float3 extent = signExtents[selected].xyz;
    float2 halfSize = max(0.04, float2(dot(abs(u),extent), dot(abs(v),extent))) / dist;
    float area = 4.0 * halfSize.x * halfSize.y;

    // Balance heuristic for one cosine ray and one uniform rectangle sample.
    // The rectangle's solid angle density is 1 / (area * cos(theta)^3).
    float cosD = dot(diffuseDir, axis);
    if (needWeight && cosD > 0.0 && all(abs(float2(dot(diffuseDir,u), dot(diffuseDir,v))) <= halfSize * cosD))
    {
        diffuseWeight = EmitterBalance(CosineDensity(saturate(dot(diffuseDir,n))),SignDensity(area,cosD),false);
    }
    float x = Random(state);
    float y = Random(state);
    float2 uv = (2.0 * float2(x,y) - 1.0) * halfSize;
    float3 direction = normalize(axis + u * uv.x + v * uv.y);
    density = SignDensity(area,saturate(dot(direction,axis)));
    return direction;
}

// Convert the area density to solid angle for every proposal covering this
// direction, including overlapping triangles. Visibility is evaluated separately.
float NeePdf(uint4 ids, float4 probabilities, float3 origin, float3 dir, uint count)
{
    float pdf = 0.0;
    [unroll(4)] for (uint i = 0; i < count; ++i)
    {
        if (probabilities[i] <= 0.0) continue;
        NeeTriangle tri = neeTriangles[max(1u, ids[i]) - 1u];
        float3 h = cross(dir, tri.v);
        float det = dot(tri.u, h);
        if (abs(det) < 1e-8) continue;
        float3 s = origin - tri.p;
        float3 q = cross(s, tri.u);
        float3 uvt = float3(dot(s,h), dot(dir,q), dot(tri.v,q)) / det;
        bool rect = tri.radius < 0.0;
        float bound = rect ? max(uvt.x,uvt.y) : uvt.x+uvt.y;
        if (all(uvt.xy >= -1e-6) && bound <= 1.000001 && uvt.z > 0.0)
            pdf += MeshDensityFromDistanceSquared(probabilities[i],rect,uvt.z*uvt.z,abs(det));
    }
    return pdf;
}

float3 SampleEmitter(float3 origin, float3 n, float3 diffuseDir, inout uint state, out float diffuseWeight,
    bool needWeight, uint tile = GuideTiles)
{
    diffuseWeight = 1.0;
    uint4 ids = EmitterProposals(origin.xy);
    float4 weights = 0.0;
    [unroll] for (uint i = 0; i < 4; ++i)
    {
        if (!ids[i]) continue;
        NeeTriangle tri = neeTriangles[max(1u, ids[i]) - 1u];
        float3 d = EmitterOffset(tri,origin);
        float d2 = dot(d,d);
        float reach = EmitterReach + abs(tri.radius);
        if (d2 < 0.0001 || d2 > reach * reach) continue;
        float inverseDistance = rsqrt(d2);
        float projected = ProjectedEmitterArea(tri,d,inverseDistance);
        float facing = saturate((dot(n,d) + abs(tri.radius)) * inverseDistance);
        weights[i] = tri.gain * projected * facing / (d2 + tri.area);
    }
    float total = dot(weights, float4(1,1,1,1));
    const bool bounds = total <= 1e-6;
    const bool companion = any(diffuseDir != 0.0);
    float density = 0.0;
    RayDesc ray;
    ray.Origin = origin;
    ray.TMin = DiffuseRayMin;
    ray.TMax = EmitterReach;
    [branch] if (bounds)
    {
        ray.Direction = SampleSignBounds(origin,n,diffuseDir,state,diffuseWeight,needWeight,total,density);
        if (dot(n,ray.Direction) <= 0.0) return 0.0;
    }
    else
    {
        weights /= total;
        float pick = Random(state);
        uint selected = 0;
        [unroll] for (uint j = 0; j < 4; ++j)
        {
            if (weights[j] > 0.0 && pick >= 0.0) selected = j;
            pick -= weights[j];
        }
        NeeTriangle target = neeTriangles[max(1u, ids[selected]) - 1u];
        float x = Random(state);
        float y = Random(state);
        float3 delta = target.p - origin + (target.radius < 0.0 ?
            x*target.u+y*target.v : sqrt(x)*lerp(target.u,target.v,y));
        // The guided estimator still has a companion on misses. Only the
        // reciprocal weight for the diffuse contribution can be skipped.
        [branch] if (companion && needWeight)
        {
            float cosine = CosineDensity(saturate(dot(n,diffuseDir)));
            diffuseWeight = EmitterBalance(cosine,NeePdf(ids,weights,origin,diffuseDir,4u),false);
        }
        if (dot(n,delta) <= 0.0) return 0.0;
        const float distanceSquared = dot(delta,delta);
        ray.Direction = delta * rsqrt(distanceSquared);
        // The sampled point is on this proposal by construction. A second
        // barycentric test can lose it on thin edges. Keep the sampled
        // distance even when the ray reaches a different emitter first.
        const float det = abs(dot(target.u,cross(ray.Direction,target.v)));
        density = MeshDensityFromDistanceSquared(weights[selected],target.radius < 0.0,distanceSquared,det);
        // Only the other three proposals can contribute overlap. Replace
        // the chosen slot with the last one before tracing visibility.
        ids[selected] = ids.w;
        weights[selected] = weights.w;
    }

    // Both proposals use the same emission stack and visibility query.
    // CountEvent aggregates a wave at one index, so split the counters.
    float survival;
    if (!KeepGuide(total,state,survival,tile)) return 0.0;
    [branch] if (bounds) CountEvent(22);
    else CountEvent(20);
    float t;
    float3 guideOnly;
    float3 emitted = TraceMeshLighting(ray,ray.TMax,t,true,EmitterReach,guideOnly).rgb;
    if (t < 0.0 || !any(emitted+guideOnly > 0.0)) return 0.0;
    [branch] if (bounds) CountEvent(23);
    else
    {
        CountEvent(21);
        density += NeePdf(ids,weights,origin,ray.Direction,3u);
        if (density <= 0.0) return 0.0;
    }
    if (tile < GuideTiles && t > 0.0) InterlockedOr(workList[GUIDE_OBSERVATIONS + tile],2u);
    float cosine = CosineDensity(saturate(dot(n,ray.Direction)));
    return WeightGuide(emitted,guideOnly,cosine,density,companion) / survival;
}

float3 SampleSign(uint2 pixel, float3 origin, float3 n, float3 diffuseDir, inout uint state, out float diffuseWeight, bool needWeight)
{
    uint2 at = ScreenTile(pixel,uint2(16,16),renderSize);
    uint tile = guideFeedback ? at.y * 16u + at.x : GuideTiles;
    return SampleEmitter(origin,n,diffuseDir,state,diffuseWeight,needWeight,tile);
}

// Keep the endpoint gap proportional for close lights. A fixed gap can
// discard the entire shadow segment between nearby surfaces.
float ShadowReach(float distanceToSource, float gap)
{
    return distanceToSource-min(gap,0.12*distanceToSource);
}

// Uniform point on a rectangle, ellipse or lateral cylinder. Colour is
// the authored total strength, so the uniform area PDF cancels with the
// reciprocal area in the normalized source. These lights have no hit mesh.
float3 EditedLight(float3 pos, float3 n, inout uint seed, float minT = ShadowRayMin)
{
    float3 result = 0.0;
    [loop] for (uint j = 0; j < areaCount; ++j)
    {
        AreaEmitter source = areaLights[j];
        float3 d = source.center - pos;
        // The near edge can still be in range when the centre falls outside.
        float bound = source.reach + source.width + source.height;
        if (source.shape < 0.5 || dot(d,d) >= bound*bound) continue;
        float3 u = normalize(cross(source.axis,abs(source.axis.z) < 0.95 ? float3(0,0,1) : float3(0,1,0)));
        float3 v = cross(source.axis,u);
        float a = Random(seed);
        float b = Random(seed);
        float3 outward = source.axis;
        if (source.shape < 1.5)
            d += (2.0*a-1.0)*source.width*u + (2.0*b-1.0)*source.height*v;
        else
        {
            float angle = a * 6.2831853;
            if (source.shape < 2.5)
                d += sqrt(b)*(source.width*cos(angle)*u + source.height*sin(angle)*v);
            else
            {
                outward = cos(angle)*u + sin(angle)*v;
                d += outward*source.width + source.axis*(2.0*b-1.0)*source.height;
            }
        }
        float dist = length(d);
        if (dist < 0.09 || dist >= source.reach) continue;
        float3 dir = d / dist;
        float power = saturate(dot(n,dir))*saturate(dot(outward,-dir));
        if (power <= 0.0) continue;
        float limit = ShadowReach(dist,0.04);
        bool building;
        uint key;
        if (QueryBlocker(pos,dir,limit,building,key,minT)) continue;
        float3 tint = 1.0;
        float fade = 1.0 - dist*dist/(source.reach*source.reach);
        result += source.color * tint * (power * fade * fade / (1.0 + dist*dist));
    }
    return result;
}

// Match deferred_lighting and local_light_specular_ggx.patch. A hidden hit
// has no G-buffer, so infer its gloss and specular mask from the DXR material.
float PaintSunHighlight(float3 n, float3 view, float roughness, float specular)
{
    const float alpha = max(roughness * roughness, 0.004);
    const float exponent = clamp(0.5 / (alpha * alpha) - 0.5, 1.0, 512.0);
    const float mask = saturate((specular - 0.015) / 0.135);
    const float scale = mask * paintSpecularScale;
    if (paintSunGGX <= 0.0)
        return scale * pow(saturate(dot(reflect(-view,n), sunDirection)), exponent);

    const float3 h = normalize(view + sunDirection);
    const float nl = saturate(dot(n,sunDirection));
    const float nv = saturate(dot(n,view));
    const float nh = saturate(dot(n,h));
    const float3 axis = sunDirection + float3(0.001,0.0013,0.0007);
    const float3 tangent = axis - n * dot(axis,n);
    const float3 x = tangent * rsqrt(max(dot(tangent,tangent), 1e-12));
    const float2 slope = float2(dot(h,x), dot(h,cross(n,x)));
    const float2 a2 = min(1.0, float2(paintLobe.z,1.0) * (2.0 / (4.0 * exponent + 2.0)));
    const float q = nh * nh + dot(slope * slope, rcp(a2));
    const float a = sqrt(a2.x * a2.y);
    const float distribution = rcp(max(1e-8, q * q * a));
    const float visibility = rcp(lerp(2.0 * nl * nv, nl + nv, sqrt(a)) + 0.0001);
    const float fresnel = lerp(0.125, 1.0, saturate(paintLobe.y * pow(1.0 - saturate(dot(sunDirection,h)), 5.0)));
    return scale * paintSunGGX * min(paintLobe.w, distribution * visibility * nl * fresnel * paintLobe.x);
}

RWTexture2D<float4> probeAtlas : register(u16);
RWTexture2D<float4> nextProbeAtlas : register(u34);

int3 ProbeBase() { return int3(floor(EyePosition()/ProbeSpacing)) - int3(ProbeRadiusXY,ProbeRadiusXY,ProbeRadiusZ); }

// Both readers sample the completed atlas. Its centre predates this
// frame's scroll, including on frames that have no fog pass.
float ProbeHistoryWeight(float3 coord)
{
    return min(ProbeAxisWeight(coord.x,historyEye.x,ProbeRadiusXY),
           min(ProbeAxisWeight(coord.y,historyEye.y,ProbeRadiusXY),
               ProbeAxisWeight(coord.z,historyEye.z,ProbeRadiusZ)));
}

uint2 ProbeAddress(int3 cell)
{
    const uint3 p = uint3(cell);
    return uint2(ProbeColumn(p.x), ProbeRow(p.y,p.z));
}

float4 ProbeTag(int3 cell, uint columnKey)
{
    int2 tile = int2(floor((float2(cell.xy)*ProbeSpacing-gridOrigin.xy-ProbeGeometryInset)/ProbeGeometryStep));
    uint i = uint(clamp(tile.y,0,15)*16 + clamp(tile.x,0,15));
    uint salt = probeGeometry[i>>2u][i&3u];
    // All four integers are exactly representable even far from the origin.
    uint key = ProbeTagKey(salt,columnKey,asuint(cell.z));
    return float4(float3(uint3(cell)&2047u),float(key));
}

float4 ProbeTag(int3 cell)
{
    return ProbeTag(cell,ProbeTagX(asuint(cell.x)) ^ ProbeTagY(asuint(cell.y)));
}

float3 ProbeRadiance(uint2 base, float3 n)
{
    // The alpha channels already contain directional free paths.
    const float4 x = probeAtlas[base + uint2(n.x < 0 ? 2 : 1,0)];
    const float4 y = probeAtlas[base + uint2(n.y < 0 ? 4 : 3,0)];
    const float4 z = probeAtlas[base + uint2(n.z < 0 ? 6 : 5,0)];
    float3 w = n*n * float3(ProbeOpenness(x.w),ProbeOpenness(y.w),ProbeOpenness(z.w));
    return (w.x*x.rgb + w.y*y.rgb + w.z*z.rgb) / max(0.001,w.x+w.y+w.z);
}

float ProbeVisibility(uint2 base, uint face, float d)
{
    float mean = probeAtlas[base+uint2(face,0)].w;
    const float excess = ProbeDepthExcess(d,mean);
    [branch] if (excess <= 0.0) return 1.0;
    float m2 = probeAtlas[base+uint2(7u+(face-1u)/3u,0)][(face-1u)%3u];
    float variance = max(0.01,m2-mean*mean);
    float p = variance/(variance+excess*excess);
    return p*p*p;
}

float DirectionalVisibility(uint2 base, float3 dir, float distanceToProbe)
{
    // Interpolate probabilities, not depths. Bias toward the blocked
    // direction when a thin wall separates two otherwise open cells.
    float3 axis = abs(dir);
    float major = max(axis.x,max(axis.y,axis.z));
    float total = 0.0, root = 0.0;
    [unroll] for (uint j = 0u; j < 3u; ++j)
    {
        float w = ProbeFaceWeight(axis[j],major);
        [branch] if (w > 0.0)
        {
            uint face = 2u*j + (dir[j] > 0.0 ? 2u : 1u);
            root += w*sqrt(ProbeVisibility(base,face,distanceToProbe));
            total += w;
        }
    }
    if ((flags & FlagProfile) && total > 1.0) CountEvent(93);
    float visibility = root / max(1.0,total);
    return visibility*visibility;
}

// Match the terminal probe contribution on full and cached receivers.
static const float ProbeBounceWeight = 0.22;

// Read the last completed world grid. Never sample the atlas being updated.
// The tag rejects wrapped cells and the stored distance rejects walls.
float3 CachedBounce(float3 pos, float3 n)
{
    if (!probeHistory || (qualityFlags & DisableProbeReturn)) return 0.0;
    const float spacing = ProbeSpacing;
    const float3 coord = (pos + n * min(0.35,0.35*spacing)) / spacing;
    const float fade = ProbeHistoryWeight(coord);
    [branch] if (fade <= 0.0) return 0.0;
    int3 cell = int3(round(coord));
    uint2 base = ProbeAddress(cell);
    float3 delta = float3(cell) * spacing - pos;
    float d = max(length(delta),0.01);
    const float facing = saturate(0.65 + dot(n,delta) / d);
    [branch] if (facing == 0.0) return 0.0;
    if (any(probeAtlas[base] != ProbeTag(cell))) return 0.0;
    float visibility = DirectionalVisibility(base,delta/d,d) * facing;
    if (visibility <= 0.0) return 0.0;
    return (fade * visibility) * ProbeRadiance(base,n);
}

float3 ProbeLight(float3 position, float3 normal);

float3 SurfaceSkySpecular(float3 normal, float3 viewDir, float hitRoughness, float3 f0)
{
    // Sky IBL for off-screen materials. Limit sky energy by local ambient
    // lighting so an interior cannot acquire an outdoor specular floor.
    const float3 reflected = reflect(-viewDir, normal);
    const float rough = saturate(hitRoughness);
    const float skyWeight = saturate(lerp(reflected.z, normal.z, rough * rough));
    const float3 sky = lerp(skyHorizonColor, skyZenithColor, skyWeight);
    const float3 ambient = max(0.0, ambientColor * ambientScale);
    const float3 environment = lerp(ambient, min(sky, 2.0 * ambient), skyWeight * (1.0 - interiorFactor * 0.9));
    const float grazing = pow(1.0 - saturate(dot(normal, viewDir)), 5.0);
    const float3 fresnel = f0 + (1.0 - f0) * grazing * (1.0 - rough);
    return environment * fresnel * (1.0 - 0.75 * rough);
}

uint CurrentLightIndex(uint oldIndex);

// Clear disc half-angle. The wider overcast lobe approximates diffuse cloud light.
float SunTangent() { return lerp(0.00465,0.036,saturate(gridOrigin.z)); }

// The host supplies falloff range separately. Do not treat it as emitter size.
float LampRadius(LocalLight light)
{
    if (light.flags & LightFlagWindow)
        return clamp(sqrt(abs(light.halfSpacing*light.pad.x)),0.12,1.5);
    if (light.flags & LightFlagVehicle) return 0.085;
    return ((light.flags & LightFlagSpot) || light.outerCos > 0.0) ? 0.14 : 0.22;
}

// All sampled local lights use the same material response, regardless of
// their rank or whether they came from temporal reuse.
void ShadeLocalMaterial(HitInfo hit, float3 pos, float3 view, float3 l, float3 rad,
    float3 f0, float roughness, inout float3 diffuse, inout float3 highlight)
{
    float3 n = hit.worldNormal;
    rad *= TerminatorWeight(hit,l);
    float3 base = hit.albedo*rad;
    bool coated = (hit.family & 2048u) != 0u;
    float transmission = coated ? CoatTransmission(hit,n,view,l) : 1.0;
    diffuse += base*transmission;
    if (!coated)
    {
        if (hit.foliage)
        {
            diffuse += base*float3(1.08,1.14,0.82)*(0.22*pow(saturate(dot(-view,l)),2.5));
            roughness = max(0.62,roughness);
        }
        else
        {
            if (hit.family & 1u) diffuse += SkinSubsurface(n,view,l,rad,hit.albedo);
            if (hit.family & 1048576u)
            {
                float sheen = pow(1.0-saturate(dot(n,view)),4.0);
                highlight += base*(0.12*sheen);
                return;
            }
        }
    }
    float3 spec = GgxHighlight(n,view,l,f0,roughness);
    if (coated || (!hit.foliage && (hit.family & 8388608u)))
        spec += MicroGlint(pos,n,view,l,hit.family,hit.flakes);
    if (coated) spec = spec*transmission + ClearcoatLobe(hit,view,l);
    highlight += rad*spec;
}

float3 LightTransmission(float3 origin, float3 direction, float minT, float limit, float weight)
{
    RayDesc segment;
    segment.Origin = origin;
    segment.Direction = direction;
    segment.TMin = minT;
    segment.TMax = limit;
    return lerp(PaneTransmission(segment,limit,ThinPaneMask),1.0,1.0-weight);
}
