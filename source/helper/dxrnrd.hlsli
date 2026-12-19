// Bridge pass 1: pack G-buffer guides and demodulated diffuse/specular bounce into NRD RELAX inputs.
[numthreads(8,8,1)]
void PrepareNrd(uint3 tid : SV_DispatchThreadID)
{
    uint2 p = tid.xy;
    if (any(p >= renderSize)) return;
    RasterSurface s = rasterSurfaces[p.y * renderSize.x + p.x];
    float4 diffSig = CurrentSignal(p);
    bool splitSpec = (giMode & RasterCompact) != 0u;
    float4 specSig = splitSpec ? CurrentSpecSignal(p) : 0.0;
    bool missing = diffSig.w < 0.0;
    diffSig.w = abs(diffSig.w);
    if ((s.material.y & (1u << 31)) || !(diffSig.w > 0.0))
    {
        nrdInMv[p] = 0.0;
        nrdInNormalRoughness[p] = float4(0.0, 0.0, 1.0, 1.0);
        nrdInViewZ[p] = 65504.0;
        nrdInDiff[p] = 0.0;
        nrdInSpec[p] = 0.0;
        return;
    }
    float3 n = UnpackOctUint(s.geometry.y);
    float2 rm = RasterRoughMetal(s);
    float3 base = float3(UnpackHalf2(s.geometry.z), UnpackHalf2(s.geometry.w).x);
    bool demod = (giMode & RasterDemod) != 0u && (splitSpec || rm.x >= 0.15) && rm.y < 0.5 && RadiancePeak(base) >= 0.04;
    float3 baseSafe = max(base, 0.04);
    float3 diffRad = demod ? (diffSig.rgb / baseSafe) : diffSig.rgb;
    HitInfo receiver = RasterMaterial(s);
    float guideRoughness = FilteredRoughness(receiver);
    float3 specRad = specSig.w > 0.0 ? specSig.rgb : 0.0;
    // Fill only skipped samples. A traced black sample is valid.
    float2 lengths = CurrentMoments(p).xy;
    bool matte = HybridMatte(receiver);
    if (matte) specRad = 0.0;
    bool fillSpec = splitSpec && !matte && specSig.w < 0.0;
    if (missing) ProfileEvent(58u);
    if (fillSpec) ProfileEvent(59u);
    if (missing || fillSpec)
    {
        float3 sumD = 0.0, sumS = 0.0;
        float sumWD = 0.0, sumWS = 0.0;
        float2 sumLengths = 0.0;
        static const int2 offs[4] = { int2(-1,0), int2(1,0), int2(0,-1), int2(0,1) };
        // The opposite corner of a 2x2 cell cannot reach its sample with
        // four axial taps. Add exactly that tap for quarter-rate receivers.
        bool diagonal = CameraLoad() >= 4u && QuarterReceiver(receiver) &&
            all(RasterSamplePixel(p) != p);
        [unroll] for (uint k = 0u; k < 5u; ++k)
        {
            if (k == 4u && !diagonal) continue;
            int2 q = k == 4u ? int2(RasterSamplePixel(p)) : int2(p) + offs[k & 3u];
            if (any(q < 0) || any(q >= int2(renderSize))) continue;
            uint2 uq = uint2(q);
            float4 nSig = CurrentSignal(uq);
            // The neighboring pixel can carry a valid glossy sample even
            // when its diffuse lobe is missing.
            if (nSig.w == 0.0) continue;
            RasterSurface ns = rasterSurfaces[uq.y * renderSize.x + uq.x];
            if ((ns.material.y & (1u << 31)) || !CompatibleRasterFilter(s,ns)) continue;
            float3 nn = UnpackOctUint(ns.geometry.y);
            float2 neighborRm = RasterRoughMetal(ns);
            if ((neighborRm.y >= 0.5) != (rm.y >= 0.5) || abs(neighborRm.x-rm.x)>0.2) continue;
            float2 neighborLengths = CurrentMoments(uq).xy;
            float zRatio = abs(abs(nSig.w) - diffSig.w) / max(diffSig.w, 0.25);
            float w = pow(saturate(dot(n, nn)), 8.0) * exp(-zRatio * 12.0);
            if (w > 1e-4)
            {
                if (missing && nSig.w > 0.0)
                {
                    float3 nBase = max(float3(UnpackHalf2(ns.geometry.z), UnpackHalf2(ns.geometry.w).x), 0.04);
                    float3 nRad = demod ? (nSig.rgb / nBase) : nSig.rgb;
                    if (k == 4u) SamplingEvent(QuarterRepaired);
                    sumLengths.x += neighborLengths.x * w;
                    sumD += nRad * w;
                    sumWD += w;
                }
                if (fillSpec)
                {
                    float4 nsSig = CurrentSpecSignal(uq);
                    if (nsSig.w > 0.0)
                    {
                        float alignment = saturate(dot(n,nn));
                        float sw = w*exp2(-(1.0-alignment)*lerp(512.0,16.0,saturate(guideRoughness*3.0)));
                        sumLengths.y += neighborLengths.y * sw;
                        sumS += nsSig.rgb * sw;
                        sumWS += sw;
                    }
                }
            }
        }
        if (missing && sumWD > 1e-4) { ProfileEvent(94u); diffRad = sumD / sumWD; lengths.x = sumLengths.x / sumWD; }
        if (fillSpec && sumWS > 1e-4) { ProfileEvent(95u); specRad = sumS / sumWS; lengths.y = sumLengths.y / sumWS; }
    }
    // Every receiver sampled local lighting, even when its diffuse bounce
    // was skipped. Transfer it only after reconstructing the missing lobe.
    // The raw resolve follows the same split if NRD validation fails.
    float4 direct = litComposite[p];
    float3 local = min(direct.rgb, nrdInDiff[p].rgb);
    if (any(local > 0.0))
    {
        litComposite[p] = float4(direct.rgb-local,direct.a);
        diffRad += demod ? local / baseSafe : local;
    }
    diffRad = all(isfinite(diffRad)) ? clamp(diffRad, 0.0, 65504.0) : 0.0;
    specRad = all(isfinite(specRad)) ? clamp(specRad, 0.0, 65504.0) : 0.0;
    nrdInNormalRoughness[p] = float4(n, saturate(guideRoughness));
    nrdInViewZ[p] = clamp(diffSig.w, 0.001, 65504.0);
    if (!all(isfinite(lengths)) || any(lengths < 0.0) || any(lengths > 65472.0))
    {
        SamplingEvent(InvalidLengths);
        lengths.x = lengths.x >= 0.0 && lengths.x <= 65472.0 ? lengths.x : 0.0;
        lengths.y = lengths.y >= 0.0 && lengths.y <= 65472.0 ? lengths.y : 0.0;
    }
    nrdInDiff[p] = float4(diffRad, lengths.x);
    nrdInSpec[p] = float4(specRad, lengths.y);
}

// Scatter a small fraction of direct light over nearby skin. Read only
// completed lighting buffers, since ResolveNrd writes litComposite in place.
bool MovingSkin(RasterSurface s)
{
    const uint mask = 1u | (1u<<24u) | (1u<<25u) | (1u<<31u);
    return (s.material.y & mask) == (1u | (1u<<24u));
}

float3 DiffuseSkinLight(uint2 p, RasterSurface s, float3 base, float3 sunlight, float3 localLight)
{
    float distanceHit = asfloat(s.geometry.x);
    float pixelWidth = distanceHit*PixelCone();
    float fade = 1.0-smoothstep(0.003,0.007,pixelWidth);
    if (fade <= 0.0) return localLight+sunlight;
    float3 n = UnpackOctUint(s.geometry.y);
    float3 estimate = sunlight/max(0.06,base)+filterScratch[p].a;
    float3 sum = 0.0;
    float total = 0.0;
    int radius = int(clamp(round(0.003/max(pixelWidth,1e-5)),1.0,4.0));
    const int2 taps[8] = {int2(1,0),int2(-1,0),int2(0,1),int2(0,-1),
                          int2(1,1),int2(-1,1),int2(1,-1),int2(-1,-1)};
    [loop] for (uint i=0u; i<8u; ++i)
    {
        int2 q = int2(p)+taps[i]*(i<4u ? 1 : radius);
        if (any(q<0) || any(q>=int2(renderSize))) continue;
        RasterSurface other = rasterSurfaces[uint(q.y)*renderSize.x+uint(q.x)];
        if (!MovingSkin(other) || !CompatibleRasterFilter(s,other)) continue;
        float dz = abs(distanceHit-asfloat(other.geometry.x));
        if (dz >= 0.012) continue;
        float alignment = dot(n,UnpackOctUint(other.geometry.y));
        float w = smoothstep(0.55,0.94,alignment)*(1.0-smoothstep(0.003,0.012,dz));
        float3 pigment = float3(UnpackHalf2(other.geometry.z),UnpackHalf2(other.geometry.w).x);
        float4 light = filterScratch[uint2(q)];
        float vis = saturate(nrdOutShadow[uint2(q)]);
        float3 sampleLight = light.rgb*(vis*vis)/max(0.06,pigment)+light.a;
        if (!all(isfinite(sampleLight))) continue;
        sum += w*(sampleLight-estimate);
        total += w;
    }
    float3 delta = base*sum*(fade/(1.0+total));
    return max(0.0,localLight+sunlight+delta*float3(0.58,0.38,0.26));
}

// Bridge pass 2: remodulate NRD RELAX denoised diffuse + add specular onto litComposite.
[numthreads(8,8,1)]
void ResolveNrd(uint3 tid : SV_DispatchThreadID)
{
    uint2 p = tid.xy;
    if (any(p >= renderSize)) return;
    RasterSurface s = rasterSurfaces[p.y * renderSize.x + p.x];
    float4 diffSig = CurrentSignal(p);
    bool isSky = (s.material.y & (1u << 31)) || !(abs(diffSig.w) > 0.0);
    if (WaveActiveAllTrue(isSky)) return;
    if (isSky) return;
    float2 rm = RasterRoughMetal(s);
    float3 base = float3(UnpackHalf2(s.geometry.z), UnpackHalf2(s.geometry.w).x);
    bool splitSpec = (giMode & RasterCompact) != 0u;
    bool demod = (giMode & RasterDemod) != 0u && (splitSpec || rm.x >= 0.15) && rm.y < 0.5 && RadiancePeak(base) >= 0.04;
    float3 baseSafe = max(base, 0.04);
#ifdef DXR_NRD_RAW
    // Validation failed before dispatch. Prepared inputs are still UAVs
    // and already include reconstruction of skipped diffuse/specular lobes.
    float3 d = nrdInDiff[p].rgb;
    float3 sp = nrdInSpec[p].rgb;
    float sunS = nrdInPenumbra[p] >= 65504.0 ? 1.0 : 0.0;
#else
    float3 d = nrdOutDiff[p].rgb;
    float3 sp = splitSpec ? nrdOutSpec[p].rgb : 0.0;
    float sunS = saturate(nrdOutShadow[p]);
#endif
    if (!all(isfinite(d))) { ProfileEvent(60u); d = 0.0; }
    if (!all(isfinite(sp))) { ProfileEvent(61u); sp = 0.0; }
    d = max(d, 0.0);
    sp = max(sp, 0.0);
    if (HybridMatte(RasterMaterial(s))) sp = 0.0;
    float3 indirect = (demod ? d * baseSafe : d) + sp;
    float3 solar = filterScratch[p].rgb;
    float3 sunAdd = solar * (sunS * sunS);
    // Mapped sunlight already includes visibility and has no deferred term.
    if ((CameraOutput() == CameraSunDiffuse || CameraOutput() == CameraSunSpecular) && any(solar > 0.0))
        WriteCameraOutput(p,rasterDiffuseAlbedo[p].rgb * (sunS * sunS));
    if (!all(isfinite(sunAdd))) sunAdd = 0.0;
    float3 direct = litComposite[p].rgb;
#ifndef DXR_NRD_RAW
    [branch] if ((giMode & RasterIndependent) && MovingSkin(s))
        direct = DiffuseSkinLight(p,s,base,sunAdd,direct);
    else
#endif
        direct += sunAdd;
    litComposite[p] = float4(min(direct + indirect, 65504.0), 1.0);
}
