float3 VisibleGGX(float3 n, float3 v, float alpha, float2 xi)
{
    float3 t = normalize(cross(abs(n.z)<0.999 ? float3(0,0,1) : float3(0,1,0),n));
    float3 b = cross(n,t);
    float3 vh = normalize(float3(alpha*dot(v,t),alpha*dot(v,b),dot(v,n)));
    float len2 = dot(vh.xy,vh.xy);
    float3 x = len2 > 1e-10 ? float3(-vh.y,vh.x,0)*rsqrt(max(len2,1e-10)) : float3(1,0,0);
    float3 y = cross(vh,x);
    float2 disk = sqrt(xi.y)*float2(cos(6.2831853*xi.x),sin(6.2831853*xi.x));
    disk.y = lerp(sqrt(saturate(1.0-disk.x*disk.x)),disk.y,0.5+0.5*vh.z);
    float3 m = disk.x*x + disk.y*y + sqrt(saturate(1.0-dot(disk,disk)))*vh;
    return normalize(alpha*(t*m.x+b*m.y)+n*max(0.0,m.z));
}

bool CompatibleRasterFilter(RasterSurface s, RasterSurface other)
{
    const uint moving = 1u<<24u;
    if ((s.material.y ^ other.material.y) & (moving|1u|2048u|16384u|(1u<<27u)|(1u<<29u))) return false;
    if (s.material.y & 2048u)
    {
        if ((s.material.y ^ other.material.y) & 62u) return false;
        if (abs(int(s.geometry.w>>26u)-int(other.geometry.w>>26u)) > 6) return false;
    }
    return !(s.material.y & moving) || s.material.z == other.material.z;
}

// Smooth subpixel normal variations on a polished film. Keep the shading
// normal and the diffuse sampling frame untouched at the same vertex.
float3 FilmReflectionNormal(uint index, float3 n)
{
    RasterSurface s = rasterSurfaces[index];
    int2 p = int2(index%renderSize.x,index/renderSize.x);
    float3 sum = n*2.0;
    float depth = asfloat(s.geometry.x);
    [unroll] for (uint j=0u; j<4u; ++j)
    {
        int2 d = int2((j&1u) ? 1 : -1,0);
        int2 q = p+((j&2u) ? d.yx : d);
        if (any(q < 0) || any(q >= int2(renderSize))) continue;
        RasterSurface tap = rasterSurfaces[uint(q.y)*renderSize.x+uint(q.x)];
        if ((tap.material.y & (1u<<31u)) || !CompatibleRasterFilter(s,tap)) continue;
        if (abs(asfloat(tap.geometry.x)-depth) > max(0.015,depth*0.005)) continue;
        float3 neighbor = UnpackOctUint(tap.geometry.y);
        sum += neighbor*smoothstep(0.9996,0.99995,dot(n,neighbor));
    }
    return normalize(sum);
}

// Resolve the smooth outer interface at native resolution after denoising.
// Cross-fade to stochastic transport on rough finishes and distant surfaces.
// Both estimators see the same packed primary hit, including dirt and decals.
float FilmCandidate(HitInfo h)
{
    if (!(giMode & RasterIndependent) || !(h.family & 2048u) || h.coatStrength <= 0.0 || h.ticker) return 0.0;
    return (1.0-smoothstep(0.065,0.10,CoatRoughness(h))) * (1.0-smoothstep(30.0,45.0,h.t));
}

// Transfer the weak tail to the existing stochastic lobe. Use this same
// split for dispatch, transport and filtering to conserve the coat energy.
float SharpFilmShare(HitInfo h)
{
    float share = FilmCandidate(h);
    if ((hybridInfo.x & HybridFilmRate) && h.t > 20.0)
        share *= lerp(1.0,smoothstep(0.08,0.22,share),smoothstep(20.0,28.0,h.t));
    return share;
}

float FilteredRoughness(HitInfo h)
{
    // Only the base and the residual rough film enter the history.
    return lerp(SpecularRoughness(h),h.roughness,SharpFilmShare(h));
}

static const float SharpReflectionRange = 192.0;

bool SelectRasterLobe(HitInfo h, float3 n, float3 incoming, float filmShare, inout uint seed, out float3 f0,
    out float3 diffuse, out bool coated, out float film, out float specWeight, out float chance)
{
    f0 = lerp(h.specular.xxx,saturate(h.albedo),h.metallic);
    float3 fresnel = lerp(f0,1.0,pow(1.0-saturate(-dot(incoming,n)),5.0));
    diffuse = saturate(h.albedo)*(1.0-h.metallic)*(1.0-fresnel);
    coated = (h.family & 2048u) != 0u && h.coatStrength > 0.0;
    film = coated ? CoatFresnel(h,-dot(incoming,n)) : 0.0;
    specWeight = film*(1.0-filmShare)+(1.0-film)*RadiancePeak(fresnel);
    chance = clamp(specWeight/max(0.001,specWeight+RadiancePeak(diffuse)),0.12,0.9);
    if (h.roughness < 0.30)
        chance = max(chance, lerp(0.75, 0.35, saturate(h.roughness / 0.30)));
    // A pure conductor has no diffuse component. Still consume the same
    // dimension so that split and inline RNG streams agree.
    if (HybridMatte(h)) chance = 0.0;
    else if (!any(diffuse > 0.0) && specWeight > 0.0) chance = 1.0;
    return Random(seed) < chance;
}

void SetBounceSegment(HitInfo h, float3 origin, float3 face, bool glossy, float glossyRange, inout RayDesc ray)
{
    float bias = OriginBias(origin,h.t);
    ray.Origin = origin+face*bias;
    ray.TMin = 0.5*bias;
    float diffuseBudget = budgetPressure;
    if (!glossy && DiffusePressure() > 0.0 && (HybridMatte(h) || OrdinaryDiffuseReceiver(h)))
        diffuseBudget = max(diffuseBudget,DiffusePressure()*smoothstep(8.0,32.0,h.t));
    ray.TMax = min(maxRayDistance,glossy ? glossyRange : lerp(18.0, 13.0, saturate(diffuseBudget)));
}

float DiffuseConfidence(float3 n, float3 direction, float selection)
{
    float pdf = CosineDensity(saturate(dot(n,direction)));
    return sqrt(selection*pdf/(pdf+0.025));
}

bool SampleRasterRay(HitInfo h, float3 n, uint pixelIndex, uint k, bool previousGlossy, inout uint seed,
    inout float3 throughput, inout RayDesc ray, out bool glossy, out float spread, inout float confidence, out GuideDraw guideDraw)
{
    guideDraw = (GuideDraw)0;
    spread = PixelCone()+0.08;
    float3 f0, diffuse;
    bool coated;
    float film, specWeight, chance;
    // Change the local BSDF before computing selection probabilities.
    // The endpoint material and the direct lighting pass stay untouched.
    float authored = h.roughness;
    if (k && parity == 22u && CameraExperiment(RegularizePaths) &&
        !(h.family & 2048u) && !h.coatCode && !h.flakes && !h.vehicleOwner)
        h.roughness = PathRoughness(authored,k,previousGlossy);
    float filmShare = k == 0u ? SharpFilmShare(h) : 0.0;
    glossy = SelectRasterLobe(h,n,ray.Direction,filmShare,seed,f0,diffuse,coated,film,specWeight,chance);
    bool separate = k == 0u && (giMode & RasterCompact);
#ifdef DXR_COMPACT_KIND
    if (!k) glossy = DXR_COMPACT_KIND != 0;
#endif
    float2 xi = CameraPair(pixelIndex,k,glossy ? DomainGlossy : DomainDiffuse);
    float3 origin = ray.Origin + ray.Direction*h.t;
    float glossyRange = 64.0;
    if (glossy)
    {
        if (h.roughness > authored) SamplingEvent(RegularizedGlossy);
        float remainingFilm = film*(1.0-filmShare);
        float probability = remainingFilm > 0.0 ? clamp(remainingFilm/max(1e-5,specWeight),0.05,0.95) : 0.0;
        bool coat = probability > 0.0 && Random(seed) < probability;
        float roughness = coat ? CoatRoughness(h) : h.roughness;
        if (k == 0u && roughness <= 0.10) glossyRange = SharpReflectionRange;
        // Resolve an optically smooth primary film as a mirror. The base
        // still samples its own GGX distribution, including on rough metals.
        bool mirror = k == 0u && coat && roughness <= 0.065;
        spread = PixelCone() + (mirror ? 0.0 : 0.06*roughness*roughness);
        float a = GgxAlpha(roughness);
        [branch] if (mirror && h.t < 35.0 && -dot(ray.Direction,n) > 0.05)
            n = FilmReflectionNormal(pixelIndex,n);
        float nv = saturate(-dot(ray.Direction,n));
        float3 m = n;
        if (!mirror && nv > 0.0) m = VisibleGGX(n,-ray.Direction,a,xi);
        float vm = saturate(-dot(ray.Direction,m));
        ray.Direction = reflect(ray.Direction,m);
        float nl = saturate(dot(ray.Direction,n));
        if (min(vm,min(nv,nl)) <= 0.0)
        {
            if (!k) SamplingEvent(ZeroHemisphere);
            else SamplingEvent(PtEndAngle);
            return false;
        }
        float3 spec = lerp(f0,1.0,pow(1.0-vm,5.0));
        if (coated)
        {
            if (coat) spec = CoatFresnel(h,vm)*(1.0-filmShare)/probability;
            else spec *= (1.0-film)*(1.0-CoatFresnel(h,nl))/(1.0-probability);
        }
        // The compact first pass reconstructs the lobes independently.
        // A perfect mirror carries only its Fresnel and discrete weights.
        float lobe = separate ? 1.0 : chance;
        if (!mirror)
        {
            float a2 = a*a;
            float rootV = GgxSmithRoot(a2,nv);
            float rootL = GgxSmithRoot(a2,nl);
            float pdf = GgxVisibleDensity(GgxDistribution(a2,saturate(dot(n,m))),nv,rootV);
            float selection = lobe*(coat ? probability : 1.0-probability);
            confidence *= sqrt(selection*pdf/(pdf+0.025));
            float coatF0 = 0.04*max(1.0,h.coatStrength);
            spec *= GgxEnergy(coat ? coatF0.xxx : f0,roughness,nv)*GgxVisibleWeight(nv,nl,rootV,rootL);
        }
        throughput *= spec/lobe;
    }
    else
    {
        if (!k) guideDraw = ChooseSector(h,origin,pixelIndex,xi);
        ray.Direction = DiffuseDirection(n,xi);
        confidence *= DiffuseConfidence(n,ray.Direction,separate ? 1.0 : 1.0-chance);
        // Match the analytic fraction in ShadeRaster for both Hybrid profiles.
        float diffuseScale = (parity == 21u && k == 0u) ? 1.0-CameraAmbientWeight(h) : 1.0;
        if (coated) diffuse *= (1.0-film)*(1.0-CoatFresnel(h,dot(n,ray.Direction)));
        throughput *= diffuse*(diffuseScale/(separate ? 1.0 : 1.0-chance));
    }
    if (RadiancePeak(throughput) < 0.005 || dot(ray.Direction,n) <= 0.0)
    {
        if (!k) SamplingEvent(ZeroThroughput);
        else SamplingEvent(PtEndWeight);
        return false;
    }
    float3 face = RayFace(h);
    if (dot(face,ray.Direction) <= 0.0)
    {
        if (!k) SamplingEvent(ZeroFace);
        else SamplingEvent(PtEndFace);
        return false;
    }
    // Roulette after sampling the second lobe, before tracing or queueing it.
    // The first endpoint has already contributed. Keep bright paths and
    // reflections intact, and cap the default surviving diffuse weight gain at 2x.
    if (k == 1u && parity == 22u && !previousGlossy && !glossy &&
        (hybridInfo.y & SampleDiffuseContinuation) && !(hybridInfo.y & ReferenceFrame) &&
        (giMode & RasterNrd) && (giMode & RasterHistoryValid) && SurfaceIsStaticMatte(h) &&
        !h.vehicleOwner && !h.coatCode && !h.flakes && !h.customPbr &&
        (h.dry || wetness <= 0.05) && RadiancePeak(throughput) < 0.25)
    {
        SamplingEvent(8u);
        float survive = SecondSurvival(RadiancePeak(throughput),hybridInfo.w);
        // Independent of the BSDF and the random stream for the next vertex.
        uint roulette = pixelIndex ^ (frame*0x9e3779b9u) ^ 0x7f4a7c15u;
        float draw = Random(roulette);
        [branch] if (SequenceEnabled(DomainRoulette))
        {
            draw = CameraPair(pixelIndex,6u,DomainRoulette).x;
            SamplingEvent(SequenceShort);
        }
        if (draw >= survive)
        {
            SamplingEvent(9u);
            return false;
        }
        throughput /= survive;
    }
    SetBounceSegment(h,origin,face,glossy,glossyRange,ray);
    return true;
}
