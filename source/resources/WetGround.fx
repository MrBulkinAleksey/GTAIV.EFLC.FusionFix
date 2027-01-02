// Wet ground in the rain (RenderWetGround in postfx.ixx): one pass at the end of the G-buffer pass,
// before any light reads it, from copies of _DEFERRED_GBUFFER_0_ to _2_ back into them, so the sun,
// the lamps, the sky's reflection and SSR all see the same wet surfaces.
//
// - Wet surfaces darken (water fills the pores) and turn glossy; walls darken only a little.
// - On flat ground puddles gather where the noise map is highest: the map is rank equalised, so
//   its threshold is the share of the ground under water. In them the colour darkens further, the
//   surface turns to a mirror and its normal flattens to the water's.
// - Rain falling into puddles rings them: three hashed grids of expanding rings tilt the normal
//   radially, so every light and reflection ripples with them.
//
// What gets wet: the material IDs (_STENCIL_BUFFER_) whose category (the ID less its 128 and 8
// bits) vec4Allow0/1 lets through, so cars and people stay as they are, and only where the
// G-buffer's vertex colour (_DEFERRED_GBUFFER_2_.z) says the sky reaches: under bridges and
// awnings the ground stays dry.

sampler2D DepthTex : register(s0);    // the log depth, copied at the end of the G-buffer pass
sampler2D AlbedoTex : register(s1);   // copies of _DEFERRED_GBUFFER_0_ to _2_
sampler2D NormalTex : register(s2);
sampler2D SpecularTex : register(s3);
sampler2D MaterialTex : register(s4); // _STENCIL_BUFFER_, the material IDs
sampler2D NoiseTex : register(s5);    // the clouds' coverage map, tiling, rank equalised

sampler2D TrackTex : register(s6);
float4 vec4TrackGrid;
float2 vec2WetPixel;
float4 vec4ProjInfo;
float fNearPlane;
float fLogDepthRange;
// View to world rows, the camera's position in w.
float4 vec4WorldX;
float4 vec4WorldY;
float4 vec4WorldZ;
float4 vec4Wet;     // wetness 0..1, the share of flat ground under puddles, rain now 0..1, seconds
float2 puddleMaterial; // gloss and specular intensity
float2 vec2Weather; // wind strength and optional world-space noise variation
float4 vec4Shape;   // 1 / puddle tile in metres, ripple strength, ripples' far end in metres, darkening
float4 vec4Allow0;  // material categories 0..3 that get wet (1) or not (0)
float4 vec4Allow1;  // and 4..7
float fDebug;       // WetGroundDebug: 1 the material categories, 2 wetness, puddles and rings

struct Targets
{
    float4 albedo : COLOR0;
    float4 normal : COLOR1;
    float4 specular : COLOR2;
    float4 mask : COLOR3;
};

float Hash(float2 p)
{
    return frac(sin(dot(p, float2(127.1, 311.7))) * 43758.5453);
}

// One grid of rings: a drop lands somewhere in each cell at a random time of its cycle, and the
// ring it makes runs out to most of the cell and fades. Returns the normal's tilt, away from the
// drop on the ring's outer side.
float2 Rings(float2 p, float cell, float rate, float seed)
{
    float2 q = p / cell + seed;
    float2 id = floor(q);
    float h = Hash(id);
    float2 centre = 0.5 + (float2(h, Hash(id + 17.0)) - 0.5) * 0.3;
    float2 d = frac(q) - centre;
    float r = length(d);
    float phase = frac(vec4Wet.w * rate + h);
    float x = r - 0.4 * phase;
    float profile = cos(40.0 * x * cell) * exp(-400.0 * x * x * cell * cell) * (1.0 - phase) * (1.0 - phase);
    return d / max(r, 1e-3) * profile;
}

// Local height relative to the centre, reconstructed without the camera translation.
// Reject foreground silhouettes and discontinuities rather than pooling water at their edges.
float BasinHeight(float2 uv, float2 offset, float3 view, float3 centre)
{
    float raw = tex2Dlod(DepthTex, float4(uv + offset * vec2WetPixel, 0, 0)).r;
    float3 v = view + float3(offset * vec4ProjInfo.xy, 0.0);
    float3 delta = v * (exp2(fLogDepthRange * raw) * fNearPlane) - centre;
    float rise = dot(delta, vec4WorldZ.xyz);
    return rise * (1.0 - smoothstep(0.06, 0.16, abs(rise))) * (1.0 - smoothstep(0.6, 1.4, length(delta)));
}

Targets Wet_PS(float2 uv : TEXCOORD0, float2 vpos : VPOS)
{
    Targets o;
    o.mask = 0.0;
    o.albedo = tex2D(AlbedoTex, uv);
    o.normal = tex2D(NormalTex, uv);
    o.specular = tex2D(SpecularTex, uv);

    float raw = tex2D(DepthTex, uv).r;
    float z = exp2(fLogDepthRange * raw) * fNearPlane;
    float3 v = float3((vpos + 0.5) * vec4ProjInfo.xy + vec4ProjInfo.zw, 1.0);
    // Evaluate derivatives before the divergent material and sky exits.
    // Camera-relative coordinates retain precision on distant streets.
    float3 centre = v * z;
    float3 tangentX = ddx(centre), tangentY = ddy(centre);
    [branch]
    if (raw <= 0.0 || raw >= 0.99999)
        return o; // sky

    // The category occupies the low three bits, independent of both flags.
    float rawId = floor(tex2Dlod(MaterialTex, float4(uv, 0, 0)).r * 255.0 + 0.4);
    float category = frac(rawId * 0.125) * 8.0;
    float allow = dot(vec4Allow0, float4(category == 0.0, category == 1.0, category == 2.0, category == 3.0)) +
                  dot(vec4Allow1, float4(category == 4.0, category == 5.0, category == 6.0, category == 7.0));

    [branch]
    if (fDebug == 1.0)
    {
        // Categories 0..7 as colours, darker with the 8 bit set.
        static const float3 kColours[8] = { float3(0.6, 0.6, 0.6), float3(1, 0, 0), float3(0, 1, 0), float3(0, 0, 1),
                                            float3(1, 1, 0), float3(1, 0, 1), float3(0, 1, 1), float3(1, 0.5, 0) };
        float3 c = kColours[0];
        for (int i = 1; i < 8; ++i)
            c = category == i ? kColours[i] : c;
        c *= frac(rawId * 0.0625) >= 0.5 ? 0.45 : 1.0;
        c = rawId >= 128.0 ? c.bgr : c;
        o.albedo.rgb = c;
        o.specular.xy = 0.0;
        return o;
    }

    float sky = smoothstep(0.25, 0.6, o.specular.z);
    // Shaded pavement retains water longer as precipitation recedes.
    float drying = saturate(vec4Wet.x-vec4Wet.z);
    float retained = (1.0-sky)*drying*(1.0-saturate(vec4Wet.x))*0.45;
    float wet = saturate(vec4Wet.x+retained) * allow * sky;
    [branch]
    if (wet <= 0.0)
    {
        if (fDebug == 2.0)
        {
            o.albedo.rgb = float3(0.0, 0.0, allow * 0.3);
            o.specular.xy = 0.0;
        }
        return o;
    }

    float4 g = o.normal;
    float3 f = frac(g.w * float3(0.998046875, 7.984375, 63.875));
    f.xy -= f.yz * 0.125;
    float3 N = normalize(g.xyz * 256.0 + f - 127.999992);

    float3 dir = float3(dot(v, vec4WorldX.xyz), dot(v, vec4WorldY.xyz), dot(v, vec4WorldZ.xyz));
    float3 P = float3(vec4WorldX.w, vec4WorldY.w, vec4WorldZ.w) + dir * z;
    float distance = length(dir * z);

    // Texture relief must not punch holes in a pool. Use the actual slope
    // except at silhouettes and degenerate quads. Reject undersides.
    float3 face = cross(tangentX, tangentY);
    float area2 = dot(face, face);
    float up = saturate(abs(dot(face, vec4WorldZ.xyz)) * rsqrt(max(area2, 1e-20)));
    float depthGap = max(abs(tangentX.z), abs(tangentY.z)) / max(z, 0.01);
    float slope = area2 > 1e-20 && depthGap < 0.08 ? up : N.z;
    float ground = smoothstep(0.7, 0.95, N.z);
    float driven = saturate(-dot(N.xy,float2(0.93,0.37)))*saturate(vec2Weather.x)*vec4Wet.z;
    wet = saturate(wet*(1.0+0.35*driven*(1.0-ground)));
    float flat = smoothstep(0.988, 0.9986, slope) * smoothstep(0.65, 0.88, N.z);

    // Use gradients from before the divergent exits for both octaves.
    // Walls and film-only settings need neither noise nor basin taps.
    float n = 0.0;
    [branch]
    if (flat > 0.0 && vec4Wet.y > 0.0)
    {
        float2 tile = P.xy * vec4Shape.x;
        float2 dx = float2(dot(tangentX, vec4WorldX.xyz), dot(tangentX, vec4WorldY.xyz)) * vec4Shape.x;
        float2 dy = float2(dot(tangentY, vec4WorldX.xyz), dot(tangentY, vec4WorldY.xyz)) * vec4Shape.x;
        float broad = tex2Dgrad(NoiseTex,tile,dx,dy).r;
        [branch] if (vec2Weather.y>0.5)
        {
            // Interpolate random UV offsets across world cells
            // with explicit gradients for stable mip selection.
            float2 cell = floor(tile);
            float2 weight = smoothstep(0.0,1.0,frac(tile));
            float2 offset = float2(Hash(cell),Hash(cell+7.0));
            float2 offsetX = float2(Hash(cell+float2(1,0)),Hash(cell+float2(8,7)));
            float2 offsetY = float2(Hash(cell+float2(0,1)),Hash(cell+float2(7,8)));
            float2 offsetXY = float2(Hash(cell+1.0),Hash(cell+8.0));
            float2 a = lerp(offset,offsetX,weight.x);
            float2 b = lerp(offsetY,offsetXY,weight.x);
            float2 shift = lerp(a,b,weight.y);
            broad = lerp(broad,tex2Dgrad(NoiseTex,tile+shift,dx,dy).r,0.55);
        }
        n = broad * 0.8 + tex2Dgrad(NoiseTex, tile * 3.7 + 0.31, dx * 3.7, dy * 3.7).r * 0.2;
        [branch]
        if (distance < 35.0 && vec4TrackGrid.w < 1.0)
        {
            float2 stepX = float2(clamp(0.4 / max(1e-4, abs(vec4ProjInfo.x) * z), 1.0, 32.0), 0.0);
            float basin = BasinHeight(uv, stepX, v, centre) + BasinHeight(uv, -stepX, v, centre)
                        + BasinHeight(uv, stepX.yx, v, centre) + BasinHeight(uv, -stepX.yx, v, centre);
            n = saturate(n + clamp(basin * 0.8, -0.10, 0.10) * (1.0 - smoothstep(20.0, 35.0, distance)) * (1.0 - vec4TrackGrid.w));
        }
    }
    // Wheel stamps reach 1, footprints stop at 0.7. Check height on stacked roads.
    [branch]
    if (vec4TrackGrid.x > 0.0 && ground > 0.0)
    {
        float4 stamp = tex2Dlod(TrackTex, float4(P.xy * vec4TrackGrid.x + vec4TrackGrid.yz, 0, 0));
        float gap = abs(frac(P.z / 64.0 - stamp.a + 0.5) - 0.5) * 64.0;
        float track = smoothstep(0.71, 0.98, stamp.b) * (1.0 - smoothstep(0.35, 0.9, gap));
        wet *= 1.0 - 0.32 * track * ground;
    }
    float threshold = 1.0 - vec4Wet.y * wet;
    float puddle = flat * smoothstep(threshold, threshold + 0.06, n);

    // Grass soaks the rain up instead of holding a film of it: green over red, saturated, blue under green
    // (yellow road markings have red at least as high as green, so they stay wet). It keeps a fifth of the
    // film's sheen and few puddles, so lawns do not turn to mirrors in the lights and in SSR.
    float3 a = o.albedo.rgb;
    float grass = smoothstep(1.0, 1.15, a.g / max(a.r, 1e-4)) * smoothstep(0.1, 0.2, 1.0 - min(a.r, a.b) / max(a.g, 1e-4)) * (a.b < a.g);
    float soak = 1.0 - 0.8 * grass;
    puddle *= 1.0 - 0.7 * grass;

    // Darker: a third on walls, all of it on the ground, more in water.
    float darken = wet * lerp(0.33, 1.0, ground) * vec4Shape.w;
    o.albedo.rgb *= 1.0 - darken * 0.48;
    o.albedo.rgb *= 1.0 - puddle * 0.28;

    // Gloss as sqrt(power / 512), specular intensity halved, as the G-buffer stores them: a wet film
    // to about power 110, water to about 410. The game multiplies the sky's reflection by ten times
    // twice the specular intensity, so water takes little more than the film: at 0.5 puddles at
    // night were pale grey sheets of reflected sky, and every ring sparkled. A film of 0.55 and 0.12
    // over all the ground turned whole streets to mirrors in the lights and SSR: 0.46 and 0.08 now,
    // and puddles a little less dark (dark water reads as a mirror too).
    float filmGloss = lerp(o.specular.y, max(o.specular.y, 0.46), wet * ground * soak);
    float filmSpec = lerp(o.specular.x, max(o.specular.x, 0.08), wet * ground * soak);
    o.mask = float4(puddle, saturate(wet * ground * soak), 0.0, 0.0);
    o.specular.y = lerp(filmGloss, puddleMaterial.x, puddle);
    // Keep the wet film unchanged while tempering puddle reflections and specular highlights.
    o.specular.x = lerp(filmSpec, puddleMaterial.y, puddle);

    // A wet film changes the material alone. Keep the packed G-buffer
    // normal intact unless a puddle actually changes the surface.
    float2 tilt = 0.0;
    [branch]
    if (puddle > 0.0)
    {
        float3 Nw = normalize(lerp(N, float3(0.0, 0.0, 1.0), puddle));
        float fade = saturate((vec4Shape.z - distance) / (vec4Shape.z * 0.6));
        float ringStrength = vec4Shape.y * vec4Wet.z * puddle * fade;
        [branch]
        if (ringStrength > 0.0)
        {
            tilt = Rings(P.xy, 0.35, 1.0, 0.0) + Rings(P.xy, 0.35 * 1.37, 0.81, 5.3) + Rings(P.xy, 0.35 * 0.83, 1.23, 11.7);
            Nw = normalize(Nw + float3(tilt * ringStrength * 0.3, 0.0));
        }
        o.normal.xyz = Nw * 0.5 + 0.5;
    }

    [branch]
    if (fDebug == 2.0)
    {
        o.albedo.rgb = float3(wet, puddle, saturate(abs(tilt.x) + abs(tilt.y)));
        o.specular.xy = 0.0;
    }
    return o;
}

technique Wet
{
    pass P0
    {
        PixelShader = compile ps_3_0 Wet_PS();
    }
}
