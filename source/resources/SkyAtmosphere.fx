// PBR sky (pbrsky.ixx): the colour of the clear sky from light scattered in an Earth-like atmosphere, after
// Hillaire, "A Scalable and Production Ready Sky and Atmosphere Rendering Technique" (EGSR 2020). Four tables:
//  - SkyTransmittance (256 x 64): how much sunlight gets through the air from a height towards a direction;
//  - SkyMultiScatter (32 x 32): the light scattered more than once, as seen from a height with the sun at an angle;
//  - SkySide (1 x 108): the reference radiance at a right angle to the sun for each SkyView row;
//  - SkyView (192 x 108): the sky seen from the camera, by the angle away from the sun's side and the elevation.
// The first two change only with the air (its haze), the last two with the sun every frame. gta_atmoscatt_clouds
// (sky_pbr.patch) reads SkyView in place of the timecycle's gradient. The table keeps the timecycle's brightness at
// every height: each direction is scaled by what the sky at the same height a right angle from the sun needs to take
// the timecycle's colour there (SkyColor, plus the azimuth colours towards the horizon, as the dome's vertex shader
// makes it), by brightness and by hue as far as fPalette says. What the atmosphere adds is how the sky changes
// around: brighter and warmer towards the sun, cooler away from it, the sunset's bands, the earth's shadow. A knee
// keeps the bright side within twice the timecycle's colour there, so neither the sky nor the clouds matched to it
// come out brighter than the game's; only the glow within 20 degrees of the sun rises higher, white as the sunlight.
//
// Units: kilometres. The tables' own frame is z up, the sun at azimuth 0.

#define PI 3.14159265

// The planet and the top of its air.
#define GROUND_RADIUS 6360.0
#define TOP_RADIUS 6460.0

// Rayleigh (air), Mie (haze) and ozone, per kilometre at sea level, and their scale heights.
static const float3 kRayleighScattering = float3(5.802e-3, 13.558e-3, 33.1e-3);
static const float kRayleighHeight = 8.0;
static const float kMieScattering = 3.996e-3;
static const float kMieExtinction = 4.440e-3;
static const float kMieHeight = 1.2;
static const float3 kOzoneAbsorption = float3(0.650e-3, 1.881e-3, 0.085e-3);
#define OZONE_CENTRE 25.0
#define OZONE_HALF_WIDTH 15.0

#define TRANSMITTANCE_STEPS 40
#define MULTISCATTER_STEPS 20
#define SKY_STEPS 30

#define TRANSMITTANCE_SIZE float2(256.0, 64.0)
#define MULTISCATTER_SIZE 32.0

sampler2D TransmittanceTex : register(s0);
sampler2D MultiScatterTex : register(s1);
sampler2D SkySideTex : register(s2);

float4 vec4Air;       // x haze (Mie) multiplier, y camera height in km, z ground albedo, w Mie phase g
float3 vec3Sun;       // towards the sun in the tables' frame: (cos elevation, 0, sin elevation)
float3 vec3SkyColour;  // the timecycle's SkyColor
float4 vec4Azimuth;    // xyz the mean of its azimuth colours times AzimuthStrength, w AzimuthHeight
float4 vec4Match;      // x fPalette: 0 brightness only, 1 the timecycle's hue too; y the ceiling next to the sun; z, w the
                       // knee and the ceiling of the sky's brightness elsewhere, in times the timecycle's at that height
float fHorizonPalette; // 1: fPalette of the timecycle's hue down to the horizon; 0: none at it, all from 10 degrees up

struct Medium
{
    float3 scattering;
    float3 extinction;
    float3 rayleigh;
    float mie;
};

Medium SampleMedium(float height)
{
    Medium m;
    const float h = max(height, 0.0);
    const float rayleighDensity = exp(-h / kRayleighHeight);
    const float mieDensity = exp(-h / kMieHeight) * vec4Air.x;
    const float ozoneDensity = max(0.0, 1.0 - abs(h - OZONE_CENTRE) / OZONE_HALF_WIDTH);
    m.rayleigh = kRayleighScattering * rayleighDensity;
    m.mie = kMieScattering * mieDensity;
    m.scattering = m.rayleigh + m.mie;
    m.extinction = m.rayleigh + kMieExtinction * mieDensity + kOzoneAbsorption * ozoneDensity;
    return m;
}

// Distance along a ray from a point r from the centre (on the z axis) with direction cosine mu to a sphere of the
// given radius, the nearer hit in front, or -1 if none.
float RaySphere(float r, float mu, float radius)
{
    const float b = r * mu;
    const float c = (r - radius) * (r + radius);
    const float disc = b * b - c;
    if (disc < 0.0)
        return -1.0;
    const float s = sqrt(disc);
    // Recover the smaller root from the product instead of subtracting nearly equal radii.
    const float q = -b - (b >= 0.0 ? s : -s);
    const float other = abs(q) > 1e-8 ? c / q : 0.0;
    const float lo = min(q, other), hi = max(q, other);
    return lo > 0.0 ? lo : (hi > 0.0 ? hi : -1.0);
}

// Bruneton's mapping of (height, direction cosine) to the transmittance table and back.
float3 SampleTransmittance(float r, float b, float rho)
{
    const float H = sqrt(TOP_RADIUS * TOP_RADIUS - GROUND_RADIUS * GROUND_RADIUS);
    const float gap = (TOP_RADIUS - r) * (TOP_RADIUS + r);
    const float s = sqrt(max(b * b + gap, 0.0));
    const float d = max(0.0, b > 0.0 ? gap / max(s + b, 1e-6) : s - b);
    const float dMin = TOP_RADIUS - r;
    const float dMax = rho + H;
    const float2 uv = float2((d - dMin) / (dMax - dMin), rho / H);
    // Half a texel in from the edges: the table's corners hold its extremes.
    const float2 texel = 1.0 / TRANSMITTANCE_SIZE;
    return tex2Dlod(TransmittanceTex, float4(uv * (1.0 - texel) + 0.5 * texel, 0, 0)).rgb;
}

// Return the ray length used to reconstruct mu so the integrator need not solve for it again.
float TransmittanceParams(float2 uv, out float r, out float mu)
{
    const float H = sqrt(TOP_RADIUS * TOP_RADIUS - GROUND_RADIUS * GROUND_RADIUS);
    const float rho = H * uv.y;
    r = sqrt(rho * rho + GROUND_RADIUS * GROUND_RADIUS);
    const float dMin = TOP_RADIUS - r;
    const float dMax = rho + H;
    const float d = dMin + uv.x * (dMax - dMin);
    mu = clamp((H * H - rho * rho - d * d) / (2.0 * r * max(d, 1e-4)), -1.0, 1.0);
    return max(0.0, d);
}

// Sunlight reaching a point r from the centre with the sun at cosine mu from its zenith: none in the planet's shadow.
float3 SunTransmittance(float r, float mu)
{
    // Only the existence of a forward ground hit matters. Avoid solving
    // both roots at every integration step.
    const float b = r * mu;
    const float gap = (r - GROUND_RADIUS) * (r + GROUND_RADIUS);
    if (gap < 0.0 || (b < 0.0 && b * b >= gap))
        return 0.0;
    return SampleTransmittance(r, b, sqrt(max(gap, 0.0)));
}

float3 MultiScatter(float r, float mu)
{
    const float2 uv = float2(mu * 0.5 + 0.5, (r - GROUND_RADIUS) / (TOP_RADIUS - GROUND_RADIUS));
    const float texel = 1.0 / MULTISCATTER_SIZE;
    return tex2Dlod(MultiScatterTex, float4(saturate(uv) * (1.0 - texel) + 0.5 * texel, 0, 0)).rgb;
}

float RayleighPhase(float c)
{
    return 3.0 / (16.0 * PI) * (1.0 + c * c);
}

// Cornette-Shanks, Henyey-Greenstein with Rayleigh's shape for forward haze.
float MiePhase(float c, float g)
{
    const float g2 = g * g;
    const float k = 3.0 / (8.0 * PI) * (1.0 - g2) / (2.0 + g2);
    return k * (1.0 + c * c) / pow(max(1.0 + g2 - 2.0 * g * c, 1e-4), 1.5);
}

// The optical depth from a point r from the centre towards cosine mu up to the top of the air.
// A table's texel centres hold its parameters from 0 to 1 at the edge texels (the lookups above put them back).
float2 TexelToUnit(float2 uv, float2 size)
{
    return (uv - 0.5 / size) / (1.0 - 1.0 / size);
}

// Compute height without subtracting nearly equal planet-sized distances.
float RayHeight(float r, float mu, float t)
{
    const float delta = (r - GROUND_RADIUS) * (r + GROUND_RADIUS) + t * (t + 2.0 * r * mu);
    return delta / (sqrt(max(0.0, GROUND_RADIUS * GROUND_RADIUS + delta)) + GROUND_RADIUS);
}

float4 Transmittance_PS(float2 uv : TEXCOORD0) : COLOR0
{
    float r, mu;
    const float tMax = TransmittanceParams(saturate(TexelToUnit(uv, TRANSMITTANCE_SIZE)), r, mu);
    const float dt = tMax / TRANSMITTANCE_STEPS;
    float3 depth = 0.0;
    [loop]
    for (int i = 0; i < TRANSMITTANCE_STEPS; ++i)
    {
        const float t = (i + 0.5) * dt;
        depth += SampleMedium(RayHeight(r, mu, t)).extinction * dt;
    }
    return float4(exp(-depth), 1.0);
}

// Midpoints of the eight equal azimuth intervals form four mirrored
// pairs about the sun's vertical plane. Each pair has identical incident
// light. All eight rays also share one height and optical depth per step.
float3 RingSunlight(float r, float4 sunUp)
{
    return 0.25 * (SunTransmittance(r, sunUp.x) + SunTransmittance(r, sunUp.y) +
                   SunTransmittance(r, sunUp.z) + SunTransmittance(r, sunUp.w));
}

float3 GroundSunlight(float sunUp)
{
    // At ground level rho is exactly zero and only the upper hemisphere contributes.
    if (sunUp <= 0.0)
        return 0.0;
    return SampleTransmittance(GROUND_RADIUS, GROUND_RADIUS * sunUp, 0.0) * saturate(sunUp);
}

// Hillaire's Psi_ms, integrated over 8 rings of 8 directions.
float4 MultiScatter_PS(float2 texel : TEXCOORD0) : COLOR0
{
    const float2 uv = saturate(TexelToUnit(texel, MULTISCATTER_SIZE));
    const float sunMu = uv.x * 2.0 - 1.0;
    const float sunHorizontal = sqrt(saturate(1.0 - sunMu * sunMu));
    // Keep the bottom row clear of ground self-intersection and the top
    // row inside the atmosphere, including for downward integration.
    const float r = GROUND_RADIUS + max(uv.y * (TOP_RADIUS - GROUND_RADIUS), 0.01);
    const float4 azimuthCos = float4(0.92387953, 0.38268343, -0.38268343, -0.92387953);
    float3 second = 0.0;
    float3 share = 0.0;
    [loop]
    for (float j = 0.0; j < 8.0; j += 1.0)
    {
        const float mu = 1.0 - (j + 0.5) / 4.0;
        const float tangent = sqrt(saturate(1.0 - mu * mu));
        const float4 sunDot = mu * sunMu + tangent * sunHorizontal * azimuthCos;
        const float ground = RaySphere(r, mu, GROUND_RADIUS);
        const float tMax = ground > 0.0 ? ground : max(RaySphere(r, mu, TOP_RADIUS), 0.0);
        const float dt = tMax / MULTISCATTER_STEPS;
        float3 throughput = 1.0;
        float3 light = 0.0;
        float3 scatter = 0.0;
        [loop]
        for (float i = 0.0; i < MULTISCATTER_STEPS; i += 1.0)
        {
            const float t = (i + 0.5) * dt;
            const float height = RayHeight(r, mu, t);
            const float pr = GROUND_RADIUS + height;
            const float4 sunUp = (r * sunMu + t * sunDot) / pr;
            const Medium m = SampleMedium(height);
            const float3 stepTransmittance = exp(-m.extinction * dt);
            const float3 weight = throughput * m.scattering * (1.0 - stepTransmittance) / max(m.extinction, 1e-7);
            light += weight * RingSunlight(pr, sunUp) / (4.0 * PI);
            scatter += weight;
            throughput *= stepTransmittance;
        }
        if (ground > 0.0)
        {
            const float4 sunUp = (r * sunMu + ground * sunDot) / GROUND_RADIUS;
            const float3 diffuse = GroundSunlight(sunUp.x) + GroundSunlight(sunUp.y) +
                                   GroundSunlight(sunUp.z) + GroundSunlight(sunUp.w);
            light += throughput * diffuse * (0.25 * vec4Air.z / PI);
        }
        second += light;
        share += scatter;
    }
    second /= 8.0;
    share /= 8.0;
    return float4(second / (1.0 - min(share, 0.99)), 1.0);
}

// View zenith cosine and view-sun cosine determine the full ray.
float3 SkyRadiance(float mu, float c)
{
    const float r = GROUND_RADIUS + max(vec4Air.y, 0.0) + 0.001;
    const float tGround = RaySphere(r, mu, GROUND_RADIUS);
    const float tTop = RaySphere(r, mu, TOP_RADIUS);
    const float tMax = tGround > 0.0 ? tGround : max(tTop, 0.0);
    const float phaseR = RayleighPhase(c);
    const float phaseM = MiePhase(c, vec4Air.w);
    float3 throughput = 1.0;
    float3 light = 0.0;
    float tPrev = 0.0;
    [loop]
    for (int i = 0; i < SKY_STEPS; ++i)
    {
        // Denser near the camera, where the air is thickest along low rays.
        const float s = (i + 0.3) / SKY_STEPS;
        const float t = tMax * s * s;
        const float dt = t - tPrev;
        tPrev = t;
        const float height = RayHeight(r, mu, t);
        const float pr = GROUND_RADIUS + height;
        const float sunMu = (r * vec3Sun.z + t * c) / pr;
        const Medium m = SampleMedium(height);
        const float3 sunLight = SunTransmittance(pr, sunMu);
        const float3 multi = MultiScatter(pr, sunMu);
        const float3 lit = m.rayleigh * (phaseR * sunLight + multi) + m.mie * (phaseM * sunLight + multi);
        const float3 stepTransmittance = exp(-m.extinction * dt);
        light += throughput * (lit - lit * stepTransmittance) / max(m.extinction, 1e-7);
        throughput *= stepTransmittance;
    }
    return light;
}

// The SkyView table's mapping, which sky_pbr.patch repeats in gta_atmoscatt_clouds: u the angle away from the
// sun's side over pi, v the elevation, square-rooted about the horizon so the horizon gets most rows.
float SkyElevation(float v)
{
    const float x = v * 2.0 - 1.0;
    return -x * abs(x) * (PI / 2.0);
}

float2 SkyViewCosines(float2 uv)
{
    const float elevation = SkyElevation(uv.y);
    const float up = sin(elevation);
    // The sun is in the XZ plane, so the Y component never contributes.
    const float sunCos = cos(elevation) * cos(uv.x * PI) * vec3Sun.x + up * vec3Sun.z;
    return float2(up, sunCos);
}

float Luminance(float3 c)
{
    return dot(c, float3(0.2126, 0.7152, 0.0722));
}

// What the sky's colour is scaled by to take the timecycle's at a point: by brightness, or channel by channel.
float3 MatchScale(float3 pbr, float3 target, float palette)
{
    const float3 byBrightness = Luminance(target) / max(Luminance(pbr), 1e-7);
    const float3 byChannel = target / max(pbr, 1e-7);
    return lerp(byBrightness, byChannel, palette);
}

// The timecycle's sky at a height (the sine of the elevation), as gta_atmoscatt_clouds' vertex shader makes it with
// the mean of its west and east azimuth colours.
float3 TimecycleSky(float up)
{
    return vec3SkyColour + vec4Azimuth.xyz * (1.0 - saturate(up * vec4Azimuth.w));
}

// All azimuths at this elevation share the same reference ray.
float3 SideRadiance(float up)
{
    return SkyRadiance(up, up * vec3Sun.z);
}

float4 SkySide_PS(float2 uv : TEXCOORD0) : COLOR0
{
    return float4(SideRadiance(sin(SkyElevation(uv.y))), 1.0);
}

float4 MatchSky(float2 cosines, float3 side)
{
    const float3 sky = SkyRadiance(cosines.x, cosines.y);
    const float3 target = TimecycleSky(max(cosines.x, 0.0));
    // The haze's glow about the sun, within some 20 degrees of it, most within 10: held at twice the timecycle's
    // there it was a dull beige smudge, at the timecycle's hue. There the ceiling rises towards vec4Match.y and the
    // hue is the air's own, the sunlight's.
    const float aureole = saturate((cosines.y - 0.9397) / (1.0 - 0.9397));
    const float nearSun = aureole * aureole;
    // The timecycle's azimuth colours at the horizon are an evening's brown; with fHorizonPalette 0 the hue there is
    // the air's own, the timecycle's coming in over the first 10 degrees up.
    const float horizon = lerp(saturate(cosines.x / 0.1736), 1.0, fHorizonPalette);
    const float3 matched = sky * MatchScale(side, target, vec4Match.x * (1.0 - nearSun) * horizon);
    // Towards a low sun the sky comes out many times the side's: past the knee its brightness rolls off towards the
    // ceiling, keeping the hue.
    const float l = Luminance(matched) / max(Luminance(target), 1e-7);
    const float knee = vec4Match.z, room = lerp(vec4Match.w, vec4Match.y, nearSun) - vec4Match.z;
    const float rolled = l <= knee ? l : knee + room * (1.0 - exp(-(l - knee) / room));
    return float4(matched * (rolled / max(l, 1e-7)), 1.0);
}

float4 SkyViewCached_PS(float2 uv : TEXCOORD0) : COLOR0
{
    return MatchSky(SkyViewCosines(uv), tex2Dlod(SkySideTex, float4(0.5, uv.y, 0.0, 0.0)).rgb);
}

// Devices without a floating-point reference target use the original two rays.
float4 SkyView_PS(float2 uv : TEXCOORD0) : COLOR0
{
    const float2 cosines = SkyViewCosines(uv);
    return MatchSky(cosines, SideRadiance(cosines.x));
}

void FullscreenQuadVS(in float4 iPos : POSITION, in float2 iUV : TEXCOORD0,
                      out float4 oPos : POSITION, out float2 oUV : TEXCOORD0)
{
    oPos = iPos;
    oUV = iUV;
}

technique SkyTransmittance
{
    pass Transmittance
    {
        VertexShader = compile vs_3_0 FullscreenQuadVS();
        PixelShader = compile ps_3_0 Transmittance_PS();
    }
}

technique SkyMultiScatter
{
    pass MultiScatter
    {
        VertexShader = compile vs_3_0 FullscreenQuadVS();
        PixelShader = compile ps_3_0 MultiScatter_PS();
    }
}

technique SkyView
{
    pass View
    {
        VertexShader = compile vs_3_0 FullscreenQuadVS();
        PixelShader = compile ps_3_0 SkyView_PS();
    }
}

technique SkySide
{
    pass Side
    {
        VertexShader = compile vs_3_0 FullscreenQuadVS();
        PixelShader = compile ps_3_0 SkySide_PS();
    }
}

technique SkyViewCached
{
    pass View
    {
        VertexShader = compile vs_3_0 FullscreenQuadVS();
        PixelShader = compile ps_3_0 SkyViewCached_PS();
    }
}
