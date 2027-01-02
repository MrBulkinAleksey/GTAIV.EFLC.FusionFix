texture DepthTex2D, HistoryTex2D, SpecularTex2D, SurfaceTex2D, NormalTex2D, SSRResultTex2D, DebugTex2D;
texture PreWaterTex2D, PostWaterTex2D;
texture PrevDepthTex2D;
texture SSRAccumTex2D;
texture SSRFallbackTex2D;
texture SSRHitDistTex2D;
texture MarchDepthTex2D;
texture MotionTex2D;
texture AlbedoTex2D, AlbedoLinearTex2D, GIPrevTex2D;
texture SceneTex2D, SkinIDTex2D, SkinLightTex2D;
texture ContactInTex2D, ContactHistTex2D;
texture RayReflectionsTex2D;
texture RayCloudTex2D;
texture WetMaskTex2D;
float3 wetReflectionScale; // puddle gain, film gain, valid wet mask and normals
sampler2D WetMaskTex
{
    Texture = <WetMaskTex2D>;
    AddressU = Clamp;
    AddressV = Clamp;
    MinFilter = LINEAR;
    MagFilter = LINEAR;
    MipFilter = NONE;
};

// Replay stores linear depth in alpha. The short glass pass replaces
// depth with hit distance for the main trace, using the denoise scratch RT.
texture VehicleGlassTex2D;
uniform float fUseVehicleGlass;
sampler2D VehicleGlassTex
{
    Texture = <VehicleGlassTex2D>;
    AddressU = Clamp;
    AddressV = Clamp;
    MinFilter = POINT;
    MagFilter = POINT;
    MipFilter = NONE;
};

sampler2D DepthTex
{
    Texture = <DepthTex2D>;
};

sampler2D HistoryTex
{
    Texture = <HistoryTex2D>;
    MinFilter = LINEAR;
    MagFilter = LINEAR;
};

// The log depth the fog pass copied along with HistoryTex, so it matches the history colour.
sampler2D PrevDepthTex
{
    Texture = <PrevDepthTex2D>;
    AddressU = Clamp;
    AddressV = Clamp;
    MinFilter = LINEAR;
    MagFilter = LINEAR;
    MipFilter = NONE;
};

sampler2D SpecularTex
{
    Texture = <SpecularTex2D>;
};

sampler2D NormalTex
{
    Texture = <NormalTex2D>;
};

sampler2D SSRResultTex
{
    Texture = <SSRResultTex2D>;
    MinFilter = POINT;
    MagFilter = POINT;
    MipFilter = NONE;
    AddressU = Clamp;
    AddressV = Clamp;
};

// Contact shadows beside indirect light in the passes that take both (GIContact*_PS): this frame's, read as
// SSRResultTex is, and last frame's accumulation, as SSRAccumTex is.
sampler2D ContactInTex
{
    Texture = <ContactInTex2D>;
    MinFilter = POINT;
    MagFilter = POINT;
    MipFilter = NONE;
    AddressU = Clamp;
    AddressV = Clamp;
};

sampler2D ContactHistTex
{
    Texture = <ContactHistTex2D>;
    AddressU = Clamp;
    AddressV = Clamp;
    MinFilter = LINEAR;
    MagFilter = LINEAR;
    MipFilter = NONE;
};

// SSRFallback_PS's guess where SSR_PS fills in, the same size as SSRResultTex.
sampler2D SSRFallbackTex
{
    Texture = <SSRFallbackTex2D>;
    AddressU = Clamp;
    AddressV = Clamp;
    MinFilter = POINT;
    MagFilter = POINT;
    MipFilter = NONE;
};

// How far SSRTrace_PS's ray went to its hit, over fMaxDistance, 0 for a miss; the same size as
// SSRResultTex. SSRTemporal_PS takes the history where the reflected image was by it.
sampler2D SSRHitDistTex
{
    Texture = <SSRHitDistTex2D>;
    AddressU = Clamp;
    AddressV = Clamp;
    MinFilter = POINT;
    MagFilter = POINT;
    MipFilter = NONE;
};

// View depth at half the full size, the nearest of each 2x2 pixels (MarchDepth_PS), which
// SSRTrace_PS's march steps through; see TraceHit.
sampler2D MarchDepthTex
{
    Texture = <MarchDepthTex2D>;
    AddressU = Clamp;
    AddressV = Clamp;
    MinFilter = POINT;
    MagFilter = POINT;
    MipFilter = NONE;
};

sampler2D DebugTex
{
    Texture = <DebugTex2D>;
};

// Temporal AA's motion vectors, see TemporalHistoryUV.
sampler2D MotionTex
{
    Texture = <MotionTex2D>;
    AddressU = Clamp;
    AddressV = Clamp;
    MinFilter = POINT;
    MagFilter = POINT;
    MipFilter = NONE;
};

// Last frame's accumulated SSR, see SSRTemporal_PS.
sampler2D SSRAccumTex
{
    Texture = <SSRAccumTex2D>;
    AddressU = Clamp;
    AddressV = Clamp;
    MinFilter = LINEAR;
    MagFilter = LINEAR;
    MipFilter = NONE;
};

// This frame's diffuse colour (_DEFERRED_GBUFFER_0_), and the indirect light deferred_lighting
// added last frame, see SSGI_PS.
sampler2D AlbedoTex
{
    Texture = <AlbedoTex2D>;
    AddressU = Clamp;
    AddressV = Clamp;
    MinFilter = POINT;
    MagFilter = POINT;
    MipFilter = NONE;
};
// The same, filtered, for GIHitBox. Its own parameter: BindEffectSamplers finds a sampler's texture
// by the sampler's name, and one sharing AlbedoTex2D was left with whatever the game had bound.
sampler2D AlbedoLinearTex
{
    Texture = <AlbedoLinearTex2D>;
    AddressU = Clamp;
    AddressV = Clamp;
    MinFilter = LINEAR;
    MagFilter = LINEAR;
    MipFilter = NONE;
};

sampler2D GIPrevTex
{
    Texture = <GIPrevTex2D>;
    AddressU = Clamp;
    AddressV = Clamp;
    MinFilter = LINEAR;
    MagFilter = LINEAR;
    MipFilter = NONE;
};

// Light scattering under the skin, see SkinScatter_PS: the lit scene before fog, the material
// IDs (_STENCIL_BUFFER_), and the light on skin being blurred.
sampler2D SceneTex
{
    Texture = <SceneTex2D>;
    AddressU = Clamp;
    AddressV = Clamp;
    MinFilter = POINT;
    MagFilter = POINT;
    MipFilter = NONE;
};

sampler2D SkinIDTex
{
    Texture = <SkinIDTex2D>;
    AddressU = Clamp;
    AddressV = Clamp;
    MinFilter = POINT;
    MagFilter = POINT;
    MipFilter = NONE;
};

sampler2D SkinLightTex
{
    Texture = <SkinLightTex2D>;
    AddressU = Clamp;
    AddressV = Clamp;
    MinFilter = POINT;
    MagFilter = POINT;
    MipFilter = NONE;
};

// The scene right before and right after the game draws water; they differ only where
// water was actually drawn.
sampler2D PreWaterTex
{
    Texture = <PreWaterTex2D>;
    AddressU = Clamp;
    AddressV = Clamp;
    MinFilter = POINT;
    MagFilter = POINT;
    MipFilter = NONE;
};

sampler2D PostWaterTex
{
    Texture = <PostWaterTex2D>;
    AddressU = Clamp;
    AddressV = Clamp;
    MinFilter = POINT;
    MagFilter = POINT;
    MipFilter = NONE;
};

sampler2D SurfaceTex
{
    Texture = <SurfaceTex2D>;
    AddressU = Wrap;
    AddressV = Wrap;
    MinFilter = LINEAR;
    MagFilter = LINEAR;
    MipFilter = NONE;
};

sampler2D RayCloudTex
{
    Texture = <RayCloudTex2D>;
    AddressU = Clamp;
    AddressV = Clamp;
    MinFilter = LINEAR;
    MagFilter = LINEAR;
    MipFilter = NONE;
};
uniform float2 vec2RayCloudBrightness; // world, vehicle paint
uniform float2 vec2RayCloudOffset;
uniform float fFineReflections;

// Last frame's DXR reflection radiance (.rgb) and linear view depth (.a), at render size.
sampler2D RayReflectionsTex
{
    Texture = <RayReflectionsTex2D>;
    AddressU = Clamp;
    AddressV = Clamp;
    MinFilter = POINT;
    MagFilter = POINT;
    MipFilter = NONE;
};

uniform float2 vec2InvViewportSize;
uniform float fNearPlane;
uniform float fLogDepthRange;
uniform float4 vec4ProjInfo;

uniform float4 vec4ViewToPrevClip[4];
// Temporal AA's motion vectors are bound (MotionTex): previous - current position in texture coordinates, without
// the jitter. Add previous minus current jitter in UV (xy), then measure
// drift on the full scene grid (zw), independent of the march resolution.
uniform float fUseMotion;
uniform float4 vec4MotionReprojection;
uniform float fUsePrevDepth; // 1 when PrevDepthTex holds the depth HistoryTex was taken with
uniform float2 vec2PrevDepthRange; // fNearPlane and fLogDepthRange of the scene PrevDepthTex was drawn in, see PrevLinearDepth

uniform float fMaxDistance;     // world units to march before giving up
uniform float fThickness;       // how deep behind a surface still counts as a hit
uniform float fEdgeFade;        // 0..0.5, screen fraction over which to fade at borders
uniform float fIntensity;       // final multiplier on confidence
uniform float fGlossBoost;      // extra intensity on shiny materials, 0 disables
uniform float fGlossCutoff;     // gloss below this is matte and reflects nothing
uniform float4 verticalFinish;  // min gloss, mask start, inverse mask width, peak gloss
uniform float fWetness;         // 0 dry to 1 raining, from the game's rain amount; 0 while wet ground is off
uniform float fWetGroundBoost;  // how many times brighter reflections on wet ground are drawn
uniform float fWaterIntensity;  // final multiplier for the water pass
uniform float4 vec4WaterPlane;  // water plane in reconstruction space, (normal.xyz, d)
uniform float fWaterBlur;       // reflection blur radius in pixels at max ray distance
uniform float fWaterNormalStrength; // ripple slope multiplier, 0 gives a flat mirror
uniform float4 vec4WaterRings;      // the rain's rings: strength, seconds, fade with distance (scale, offset); 0 none

uniform float4 vec4WaterToView[3];
uniform float4 vec4WaterWorldX;
uniform float4 vec4WaterWorldY;

uniform float fDebugMode; // SSR debug view from the graphics menu, see SSRDebug_PS
uniform float fUseGBufferNormals; // 1 reads the G-buffer normal, 0 rebuilds it from depth
uniform float fDenoiseRadius;     // SSR smoothing radius in pixels, see SSRDenoise_PS
uniform float fDenoiseSSROnly;    // 2 for hybrid SSR/DXR, 1 for SSR alone, 0 for other passes
uniform float fPassThinObjects;   // 1 lets a ray that went far behind an object carry on
uniform float fStepsPerPixel;     // march steps per pixel of a ray on this pass's target, 1 / SSRStepPixels
uniform float fMarchFullDepth;    // 1 marches through the full size depth instead of MarchDepthTex (SSRMarchFullDepth, temporary, to compare)
uniform float fStepJitter;        // 1 shifts each pixel's steps by up to one step (set per pass: SSR and contact shadows each have their own switch)
uniform float fUseRayReflections; // 1 when RayReflectionsTex holds last frame's DXR reflections
uniform float3 rayFrameStamp;
uniform float2 vec2RayReflectionInvSize; // 1 / render size of RayReflectionsTex

// FXC can evaluate both operands of &&. Keep the stamp read inside
// the branch so GI, contact shadows and SSR hits need no DXR lookup.
bool HasCurrentRayFrame(bool needed)
{
    [branch]
    if (needed && fUseRayReflections > 0.5)
        return all(tex2Dlod(RayReflectionsTex, float4(0, 0, 0, 0)).rgb == rayFrameStamp);
    return false;
}

uniform float2 vec2NoiseOffset;   // pixels, moves where PixelJitter is read every frame while the passes accumulate (FrameHistory::NoiseOffset), 0 otherwise
uniform float fTowardCamera;      // 0..1, how far reflections pointing back at the camera reach
uniform float fReflectionBlur;    // blur radius in pixels a reflection reaches at fMaxDistance, 0 keeps it sharp
uniform float fDistanceFade;      // reflections fade out towards this distance from the surface, 0 disables
uniform float fTemporalBlend;     // share of last frame's SSR kept each frame, 0 while there is none to keep
uniform float fTemporalAnySurface; // 1 while accumulating indirect light, which every surface gets, not only glossy ones
uniform float fFallback;          // 0..1, strength of the fill from past what hid the ray (ScreenFallback), see SSRFallback_PS
uniform float fNeighbourFill;     // 0..1, strength of the fill from the hits around a miss (NeighbourFill, SSRSpread_PS)
uniform float fFillMinDistance;   // over fMaxDistance: hits nearer than this along their ray fill no misses (0: all do)
uniform float fVehicleScale = 1.0; // SSRVehicleUnits / (10 x the scene reflection scale) on car bodies, SkinIDTex their material IDs
uniform float fSpreadRadius;      // pixels, how far SSRSpread_PS looks this step
uniform float fContactBlend;      // GIContactTemporal_PS: share of last frame's contact shadows kept, 0 while there is none

// Contact shadows, see ContactShadows_PS.
uniform float4 vec4SunView;         // direction towards the sun in reconstruction space, w 0 if unknown
uniform float fCSLength;            // world units a contact shadow ray travels
uniform float fCSThickness;         // how deep behind the scene a sample may land and still occlude
uniform float fCSMaxViewDistance;   // contact shadows fade out towards this view distance
uniform float fCSIntensity;         // strength, 0..1
uniform float fCSGrassGloss;        // GPU grass's gloss in 1023ths (GpuGrass.fx), 0 = none: no contact shadows on it

// Screen space indirect light, see SSGI_PS.
uniform float fGIRayLength;         // world units an indirect light ray travels
uniform float fGIThickness;         // how deep behind the scene a sample may land and still be a hit
uniform float fGIMaxViewDistance;   // indirect light fades out towards this view distance
uniform float fGIIntensity;         // multiplier on the light gathered
uniform float fGIMaxBrightness;     // brightness a single hit may bring, so a headlight or neon sign does not flare
uniform float fGIFeedback;          // share of last frame's indirect light a hit takes back out, 0 while there is none
uniform float fGIOcclusion;         // 0..1, how much of the ambient the indirect light takes the place of where its rays hit
uniform float fGIRespectAO;         // 1 when SpecularTex holds the occlusion deferred_lighting multiplies the ambient by, see SSGI_PS

// Light scattering under the skin, see SkinScatter_PS.
// xy gives the UV offset at unit depth, z the last depth with distinct
// point samples on either axis and w the length of one kernel unit in metres.
uniform float4 vec4SkinStep;
uniform float fSkinStrength;        // 0..2, the share of light that scatters, times the skin profile's

#ifndef GI_RAYS
#define GI_RAYS 4
#endif
#ifndef GI_STEPS
#define GI_STEPS 8
#endif

#ifndef CS_STEPS
#define CS_STEPS 16
#endif

static const float HISTORY_CLAMP = 8.0;
static const float SSR_SCALE = 1.0;

float3 SampleHistory(float2 uv)
{
    return clamp(tex2Dlod(HistoryTex, float4(uv, 0, 0)).rgb, 0.0, HISTORY_CLAMP) * SSR_SCALE;
}

// Material IDs belong to the current frame, even when the colour came
// from a different pixel in the previous one.
static float2 gTraceSurfaceUV = 0.0;

// Vehicle IDs round to 2 modulo 8. Shift [1.5, 2.5) to the start of
// each eight-ID block before taking the fraction. This preserves the
// quarter-step skin tag and avoids signed fmod in the glass tap loop.
bool VehicleMaterial(float encoded)
{
    return frac(encoded * (255.0 / 8.0) - 1.5 / 8.0) < 1.0 / 8.0;
}

float3 SampleHistoryBlurred(float2 uv, float radiusPixels)
{
    // The late lens replay carries the original HDR colour. Keep a bright
    // vehicle hit sharp instead of averaging it with four dark body taps.
    float3 centre = tex2Dlod(HistoryTex, float4(uv, 0, 0)).rgb;
    float3 c = clamp(centre, 0.0, HISTORY_CLAMP) * SSR_SCALE;
    [branch]
    if (max(centre.x, max(centre.y, centre.z)) > HISTORY_CLAMP)
    {
        if (VehicleMaterial(tex2Dlod(SkinIDTex, float4(gTraceSurfaceUV, 0, 0)).r))
            return clamp(centre, 0.0, 32.0) * SSR_SCALE;
    }

    // History has no mip chain. Explicit LOD keeps FXC from hoisting
    // the four gradient-dependent reads out of the blur branch.
    [branch] if (radiusPixels > 0.0)
    {
        float2 r = radiusPixels * vec2InvViewportSize;
        c += SampleHistory(uv + r);
        c += SampleHistory(uv - r);
        c += SampleHistory(uv + float2(r.x, -r.y));
        c += SampleHistory(uv + float2(-r.x, r.y));
        c *= 0.2;
    }
    return c;
}

#ifndef NUM_STEPS
#define NUM_STEPS 32
#endif
#ifndef NUM_REFINE_STEPS
#define NUM_REFINE_STEPS 8
#endif

float DecodeDepth(float rawDepth)
{
    return exp2(fLogDepthRange * rawDepth) * fNearPlane;
}

float LinearDepth(float2 uv)
{
    return DecodeDepth(tex2Dlod(DepthTex, float4(uv, 0, 0)).r);
}

// Last frame's view depth at uv. Its log depth goes back to view depth with last frame's near and
// far planes: the game moves the near plane as the camera closes in on a wall, and decoded with this
// frame's, the depth of every surface differed from last frame's, which dropped every history.
float PrevLinearDepth(float2 uv)
{
    return exp2(vec2PrevDepthRange.y * tex2Dlod(PrevDepthTex, float4(uv, 0, 0)).r) * vec2PrevDepthRange.x;
}

float3 ReconstructViewPos(float2 S, float z)
{
    return float3(((S.xy + 0.5f) * vec4ProjInfo.xy + vec4ProjInfo.zw) * z, z);
}

float2 ViewToUV(float3 P)
{
    // Keep pixel-to-UV conversion uniform across all steps of the ray.
    float2 scale = vec2InvViewportSize / vec4ProjInfo.xy;
    return (P.xy / P.z - vec4ProjInfo.zw) * scale;
}

// Ray taps exclude both endpoints, unlike history UVs which include zero.
bool OutsideRayViewport(float2 uv)
{
    float2 margin = min(uv, 1.0 - uv);
    return min(margin.x, margin.y) <= 0.0;
}

// Keep rays travelling towards the camera in front of the near plane.
float ScreenRayLength(float startZ, float dirZ, float limit)
{
    return dirZ < 0.0 ? min(limit, (startZ - fNearPlane * 2.0) / -dirZ) : limit;
}

float4 HistoryDirection(float3 direction)
{
    return direction.x * vec4ViewToPrevClip[0] + direction.y * vec4ViewToPrevClip[1]
         + direction.z * vec4ViewToPrevClip[2];
}

float4 HistoryClip(float3 P)
{
    return HistoryDirection(P) + vec4ViewToPrevClip[3];
}

float2 HistoryUV(float4 clip)
{
    if (clip.w <= 0.0)
        return float2(-1.0, -1.0);

    return (clip.xy / clip.w) * float2(0.5, -0.5) + 0.5;
}

// Where the surface at uv was last frame, for the accumulations. The camera alone takes it to HistoryUV; with
// temporal AA's motion vectors, peds, vehicles and objects that moved themselves are followed too.
// checkDepth indicates whether clip.w still predicts the surface depth. Accumulations can use a
// neighbourhood clamp when it does not. Direct scene lookups need a depth estimate either way.
float2 MotionHistoryUV(float2 uv, float4 clip, uniform bool direct, out bool checkDepth)
{
    float2 prevUV = HistoryUV(clip);
    checkDepth = true;
    [branch]
    if (fUseMotion > 0.0 && clip.w > 0.0)
    {
        // MotionUV saturates off-screen vectors before the jitter correction.
        float2 velocity = tex2Dlod(MotionTex, float4(uv, 0, 0)).xy;
        float2 moved = all(abs(velocity) < 1.0) ? uv + velocity + vec4MotionReprojection.xy : -1.0;
        float2 drift = moved - prevUV;
        if (direct)
        {
            // Match ReceiverHistoryDepth in rasterhistory.hlsli. A one-pixel
            // diagonal displacement matters even in a half-size pass.
            float2 pixels = drift * vec4MotionReprojection.zw;
            checkDepth = dot(pixels, pixels) < 1.0;
        }
        else
            checkDepth = all(abs(drift) <= 1.5 * vec2InvViewportSize);
        prevUV = moved;
    }
    return prevUV;
}

float2 TemporalHistoryUV(float2 uv, float4 clip, out bool checkDepth)
{
    return MotionHistoryUV(uv, clip, false, checkDepth);
}

// XY motion relocates a sample but cannot predict its change in depth.
// For an independently moving surface use the current view depth, as
// the helper does for receiver history. Reject unrelated layers even
// when the motion vector lands exactly on a silhouette.
float2 SurfaceHistoryUV(float2 uv, float4 clip, float depth, out float expectedDepth)
{
    bool cameraOnly;
    float2 previous = MotionHistoryUV(uv, clip, true, cameraOnly);
    expectedDepth = cameraOnly ? clip.w : depth;
    return previous;
}

bool OutsideViewport(float2 uv)
{
    return !(all(uv >= 0.0) && all(uv < 1.0));
}

float HistoryDepthTolerance(float z)
{
    return 0.05 * z + 0.1;
}

// Include the bounds test in the branch guarding the texture read. A
// logical operator at the call site can still evaluate both operands.
bool HistoryMatches(float2 uv, float expectedZ, bool checkDepth, bool offScreen)
{
    [branch]
    if (!offScreen && fUsePrevDepth > 0.0 && checkDepth)
        return abs(PrevLinearDepth(uv) - expectedZ) <= HistoryDepthTolerance(expectedZ);
    return !offScreen;
}

float3 ViewPosFromUVZ(float2 uv, float z)
{
    return ReconstructViewPos(uv / vec2InvViewportSize - 0.5f, z);
}

float3 ViewPosAtUV(float2 uv)
{
    return ViewPosFromUVZ(uv, LinearDepth(uv));
}

float3 ReconstructNormal(float2 uv, float3 C)
{
    float2 dx = float2(vec2InvViewportSize.x, 0.0);
    float2 dy = float2(0.0, vec2InvViewportSize.y);

    float3 l = ViewPosAtUV(uv - dx);
    float3 r = ViewPosAtUV(uv + dx);
    float3 d = ViewPosAtUV(uv - dy);
    float3 u = ViewPosAtUV(uv + dy);

    float3 dpdx = (abs(l.z - C.z) < abs(r.z - C.z)) ? (C - l) : (r - C);
    float3 dpdy = (abs(d.z - C.z) < abs(u.z - C.z)) ? (C - d) : (u - C);

    return normalize(cross(dpdy, dpdx));
}

// _DEFERRED_GBUFFER_1_ decoded the way deferred_lighting decodes it, in world space.
float3 GBufferNormalVector(float2 uv)
{
    float4 g = tex2Dlod(NormalTex, float4(uv, 0, 0));
    float3 f = frac(g.w * float3(0.998046875, 7.984375, 63.875));
    f.xy -= f.yz * 0.125;
    return g.xyz * 256.0 + f - 127.999992;
}

float3 GBufferNormalWorld(float2 uv)
{
    return normalize(GBufferNormalVector(uv));
}

// vec4WaterToView rotates world into reconstruction space; its transpose rotates back.
float3 ViewToWorld(float3 v)
{
    return v.x * vec4WaterToView[0].xyz + v.y * vec4WaterToView[1].xyz + v.z * vec4WaterToView[2].xyz;
}

float3 WorldToView(float3 v)
{
    return float3(dot(vec4WaterToView[0].xyz, v),
                  dot(vec4WaterToView[1].xyz, v),
                  dot(vec4WaterToView[2].xyz, v));
}

// The same normal in reconstruction space. Rebuilding normals from depth does not work here:
// depth precision makes neighbouring pixels of a car panel read the same depth, so the normal
// faces the camera and the reflected ray heads straight back, and roads turn into noise.
float3 GBufferNormal(float2 uv)
{
    return normalize(WorldToView(GBufferNormalVector(uv)));
}

// Interleaved gradient noise in (0, 1], fixed per pixel so it does not flicker between frames.
float PixelJitter(float2 pixel)
{
    return 1.0 - frac(52.9829189 * frac(dot(pixel, float2(0.06711056, 0.00583715))));
}

// For debug view 3: the view depth of the last TraceHit's hit, and its ray's view
// depth direction (negative towards the camera).
static float gTraceHitZ = 0.0;
static float gTraceRayZ = 0.0;

// The reflected ray of the surface at C with normal n, on the screen: where it starts (P0, uv0)
// and where it would end (uv1) at fMaxDistance, its inverse view depths for perspective
// correct stepping, the share of it before it leaves the screen (tEnd) and how much rays
// pointing back at the camera keep (facing). Both the march and the fill
// project the same ray without sharing mutable screen coordinates.
struct ReflectionRay
{
    float3 P0, direction;
    float2 uv0, uv1;
    float invZ0, invZ1;
    float tEnd;
    float facing;
    float len; // from P0 to the far end, uv1, in view space
};

bool SetupReflectionRay(float3 C, float3 n, out ReflectionRay ray)
{
    ray = (ReflectionRay) 0;
    float z = C.z;
    float3 V = normalize(C);
    float3 R = reflect(V, n);
    ray.direction = R;

    // Rays reflected back towards the camera see the side of things the screen does not show:
    // a door with a ped crouching between it and the camera should show his front, the screen
    // holds his back, and the hit jumps between his back, his outline and what is behind him.
    // At fTowardCamera 0 they fade from a cosine of 0.25 between view and reflection and are
    // gone at -0.25, which keeps the ped out of the door; at 1 they keep full weight down to
    // -0.5 and fade by -0.8, which lets a roof seen steeply from above (about -0.5) reflect.
    float cosVR = dot(V, R);
    ray.facing = lerp(saturate(cosVR * 2.0 + 0.5), saturate((cosVR + 0.8) / 0.3), fTowardCamera);
    if (ray.facing <= 0.0)
        return false;

    ray.P0 = C + n * max(fMaxDistance / (float) NUM_STEPS * 0.1, z * 0.01);

    // With the camera looking down at a roof or bonnet more steeply than about 45 degrees,
    // the reflected ray heads up the screen towards what stands behind the car, but its view
    // depth shrinks. Those rays are traced too, stopping in front of the near plane so both
    // ends stay projectable; dropping them made reflections vanish as the camera tilted down.
    float len = fMaxDistance;
    if (R.z < 0.0)
        len = min(len, (ray.P0.z - fNearPlane * 2.0) / -R.z);
    if (len <= 0.0)
        return false;
    float3 P1 = ray.P0 + R * len;
    ray.len = len;

    ray.uv0 = ViewToUV(ray.P0);
    ray.uv1 = ViewToUV(P1);
    ray.invZ0 = 1.0 / ray.P0.z;
    ray.invZ1 = 1.0 / P1.z;

    float2 dUV = ray.uv1 - ray.uv0;
    float2 tEdge = (step(0.0, dUV) - ray.uv0) / (abs(dUV) < 1e-5 ? 1e-5 : dUV);
    ray.tEnd = clamp(min(tEdge.x, tEdge.y), 0.0, 1.0);
    return true;
}

// The view depth the march compares its ray with at uv, see TraceHit.
float MarchDepth(float2 uv)
{
    return fMarchFullDepth > 0.0 ? LinearDepth(uv) : tex2Dlod(MarchDepthTex, float4(uv, 0, 0)).r;
}

// Marches the reflected ray of the surface at C with normal n. The hit is (where to read it in
// HistoryTex, confidence 0..1, the ray's length over fMaxDistance), 0 for a miss; HitColour
// turns it into a colour.
// jitter in (0, 1] shifts every step of this pixel's ray by up to one step.
// distanceFade: reflections fade out towards this distance from the surface, 0 disables.
float4 TraceHit(float3 C, float3 n, float jitter, float distanceFade)
{
    ReflectionRay ray;
    if (!SetupReflectionRay(C, n, ray))
        return 0.0;
    gTraceRayZ = ray.direction.z;
    float facing = ray.facing;
    float2 uv0 = ray.uv0;
    float2 uv1 = ray.uv1;
    float invZ0 = ray.invZ0;
    float invZ1 = ray.invZ1;
    float tEnd = ray.tEnd;
    float2 dUV = uv1 - uv0;

    // A ray short on screen needs fewer steps: a car far away reflects over a few dozen pixels,
    // and all NUM_STEPS there sampled each pixel several times. About one step per two pixels
    // of the ray (fStepsPerPixel 0.5) keeps the last and longest step, twice the average, within
    // a few pixels; with the steps moving every frame the accumulation makes up for fewer.
    float rayPixels = length(dUV * tEnd / vec2InvViewportSize);
    float steps = clamp(ceil(rayPixels * fStepsPerPixel), 12.0, (float) NUM_STEPS);

    // Steps grow with the square of their index: a few centimetres next to the surface, where
    // a ped standing by a car is, about twice the even spacing at the far end. Even steps a
    // metre apart stepped over a leg next to the bonnet, so only some pixels caught it and its
    // reflection came out as several shifted slices.
    // Each pixel starts its steps up to one step later (jitter), so neighbouring rows do not
    // all catch or all miss a thin object such as a tree trunk in step with each other; that
    // showed as regular bands, the offset leaves fine noise that the smoothing pass removes.
    float hit = 0.0;
    float hitLo = 0.0;
    float hitHi = 0.0;
    float prevT = 0.0;
    float prevDelta = -1.0;
    // How far the ray travelled hidden behind what the screen shows, and how far it had come
    // when it first went far behind something (-1 if it never did), as shares of ray.len: the
    // view space point at t is P0 + (P1 - P0) * t * invZ1 * rayZ, so its distance from P0 takes
    // two multiplications instead of building the point and its length every step.
    float hidden = 0.0;
    const bool passThin = fPassThinObjects > 0.0;
    float firstHidden = -1.0;
    float prevU = 0.0;

    // One loop, no nested refinement inside it: D3DX compiles this effect while the game
    // loads, and an unrolled refinement inside the march made it take long enough to look
    // like a hang.
    // The march reads MarchDepthTex, the nearest depth of each 2x2 pixels, already linear: its
    // reads fall four times as close together in the texture cache, which is most of what a
    // step costs, and need no decoding. Nearest, so a ray does not slip past a thin pole between
    // two of its samples; the refinement below finds the hit in the full size depth.
    [loop] [fastopt]
    for (int i = 0; i < NUM_STEPS; ++i)
    {
        if ((float) i >= steps)
            break;
        float s = ((float) i + jitter) / steps;
        float t = tEnd * s * s;

        float2 sampleUV = lerp(uv0, uv1, t);
        float rayZ = 1.0 / lerp(invZ0, invZ1, t);

        float delta = rayZ - MarchDepth(sampleUV);

        // The ray went behind the scene since the last sample, which was in front of it.
        // Estimate where it crossed from the two samples and judge the thickness there, not
        // at this sample, where it depended on where the step happened to land. Far behind
        // means the ray passed behind a thin object standing in front of what it was
        // crossing, such as a trunk in front of a wall: it carries on and may still hit the
        // wall, instead of ending as a miss.
        if (delta > 0.0 && prevDelta <= 0.0)
        {
            float tc = lerp(prevT, t, saturate(-prevDelta / max(delta - prevDelta, 1e-5)));
            float zc = 1.0 / lerp(invZ0, invZ1, tc);
            float crossDelta = zc - MarchDepth(lerp(uv0, uv1, tc));
            float crossThickness = abs(rayZ - 1.0 / lerp(invZ0, invZ1, prevT)) + fThickness;
            if (crossDelta <= crossThickness)
            {
                hit = 1.0;
                hitLo = prevT;
                hitHi = t;
                break;
            }
            if (firstHidden < 0.0)
                firstHidden = prevU;
            if (!passThin)
                break;
        }

        float u = t * invZ1 * rayZ;
        if (delta > 0.0)
            hidden += u - prevU;
        prevU = u;
        prevT = t;
        prevDelta = delta;
    }

    if (hit <= 0.0)
        return 0.0;
    hidden *= ray.len;
    firstHidden *= ray.len;

    // Binary refinement between the last sample in front of the scene and the first behind it.
    float lo = hitLo;
    float hi = hitHi;
    [loop]
    for (int j = 0; j < NUM_REFINE_STEPS; ++j)
    {
        float mid = (lo + hi) * 0.5;
        float midZ = 1.0 / lerp(invZ0, invZ1, mid);
        if (midZ - LinearDepth(lerp(uv0, uv1, mid)) > 0.0)
            hi = mid;
        else
            lo = mid;
    }

    float2 finalUV = lerp(uv0, uv1, hi);
    float hitZ = 1.0 / lerp(invZ0, invZ1, hi);
    float surfZ = LinearDepth(finalUV);
    // Behind the surface, as the refinement leaves a ray that crossed it, or in front of it: the
    // march's nearest of four pixels can show a crossing next to a pole's outline that the full
    // size depth does not have, and the ray there runs on in front of what lies beyond.
    float hitDelta = abs(hitZ - surfZ);
    float hitThickness = abs(hitZ - 1.0 / lerp(invZ0, invZ1, lo)) + fThickness;
    float3 hitP = ViewPosFromUVZ(finalUV, hitZ);
    gTraceHitZ = hitP.z;
    gTraceSurfaceUV = finalUV;

    // The surface the depth buffer holds where the ray hit; hitP is up to a thickness off it.
    float3 surfP = ViewPosFromUVZ(finalUV, surfZ);
    // Follow the object struck by the ray. A stationary camera can still
    // see a moving light several pixels from its previous position.
    float prevSurfZ;
    float2 histUV = SurfaceHistoryUV(finalUV, HistoryClip(surfP), surfZ, prevSurfZ);

    float2 edge = saturate(min(min(finalUV, histUV), 1.0 - max(finalUV, histUV)) / max(fEdgeFade, 1e-4));
    float e = min(edge.x, edge.y);
    float confidence = e * e * (3.0 - 2.0 * e);

    float rayLen = length(hitP - C);

    confidence *= facing;
    confidence *= saturate((1.0 - rayLen / fMaxDistance) * 4.0);
    // Car paint is no perfect mirror: it shows what stands next to it and barely what stands
    // metres away, such as a ped between the camera and a door at night.
    if (distanceFade > 0.0)
        confidence *= 1.0 - smoothstep(distanceFade * 0.5, distanceFade, rayLen);
    confidence *= 1.0 - smoothstep(hitThickness * 0.75, hitThickness, hitDelta);
    // Behind an object the screen holds nothing, so a ray passing there may have run into
    // something it does not show. Behind a trunk that is a few dozen centimetres; behind a ped
    // standing metres in front of a door, with the camera turned so the door shows next to his
    // shoulder, rays from the door ran a metre or more behind him and took the colour of the
    // pavement beyond: a bright strip on the door beside him. The longer the hidden stretch,
    // the less a hit after it counts. That is only for rays that went out of view right off
    // the surface: one that crossed half a metre of the scene first and then passed behind
    // the player to the road beyond hit the same road as the rays beside his figure, and
    // fading it left the figure darker on the car.
    if (firstHidden >= 0.0 && firstHidden < 0.5)
        confidence *= 1.0 - smoothstep(0.4, 0.8, hidden);

    // The colour comes from the history, the hit from this frame's depth. Next to an outline
    // the history pixel can belong to what is in front or behind: a white roof behind a ped's
    // legs gave his reflection a bright rim, and a ped a few metres in front of the road a car
    // door reflects, moved by a pixel or two since, put his dark figure into the door. The
    // depth copied with the history tells them apart. It is compared at the surface the depth
    // buffer holds, with the temporal passes' tolerance: the ray's thickness grows with its
    // step to metres far out and let the ped through. The edge fade above
    // already rejects off-screen samples before the depth read.
    [branch]
    if (fUsePrevDepth > 0.0 && confidence > 0.0)
    {
        float prevZ = PrevLinearDepth(histUV);
        float tolerance = HistoryDepthTolerance(prevSurfZ);
        confidence *= 1.0 - smoothstep(tolerance * 0.5, tolerance, abs(prevZ - prevSurfZ));
    }

    return float4(histUV, confidence, saturate(rayLen / fMaxDistance));
}

// The colour of a hit from TraceHit, blurred by blurPixels at fMaxDistance, with its confidence.
float4 HitColour(float4 hit, float blurPixels)
{
    [branch] if (hit.z <= 0.0)
        return 0.0;
    float3 colour = SampleHistoryBlurred(hit.xy, blurPixels * hit.w);
    if (any(colour != colour))
        return 0.0;
    return float4(colour, hit.z);
}

float DryReflectionWeight(float gloss)
{
    return smoothstep(fGlossCutoff, fGlossCutoff + 0.2, gloss) * (1.0 + fGlossBoost * gloss);
}

// How strongly SSR may show at this pixel, 0 where the ray is not worth tracing: the sky,
// matte surfaces, and surfaces deferred_lighting would not show a reflection on anyway. It
// scales its reflection by 2 * x * z of _DEFERRED_GBUFFER_2_, so only a pixel where x or z is
// exactly zero (in 8 bits) is skipped, as foliage stores both as zero. Testing the product
// instead skipped car paint, whose small x times a small z fell under one 8-bit step though
// the game still multiplies the result up into a visible reflection.
// Use the specular mask only to recover polished vertical regions of a shared
// material. Weighting all surfaces by x would classify car bodies as matte.
// While it rains, ground facing up (roads, pavements) reflects too though its gloss is under
// fGlossCutoff: the game keeps the gloss it has dry and only strengthens its own sky reflection
// in the rain. wetOnly is how much of the weight comes from that alone, for SSR_PS to brighten.
float SSRSurfaceWeight(float2 uv, out float wetOnly, out float rawDepth, out float gloss,
    bool testOnly, bool allowFinish, out float finishGloss)
{
    wetOnly = 0.0;
    gloss = 0.0;
    finishGloss = 0.0;
    rawDepth = tex2Dlod(DepthTex, float4(uv, 0, 0)).r;
    if (rawDepth >= 0.9999)
        return 0.0; // sky
    if (fGlossCutoff < 0.0)
        return 1.0; // no specular G-buffer bound
    float3 spec = saturate(tex2Dlod(SpecularTex, float4(uv, 0, 0)).xyz);
    if (min(spec.x, spec.z) < 0.5 / 255.0)
        return 0.0;
    gloss = spec.y;
    // The hybrid trace also needs the finish on already glossy surfaces
    // to keep a DXR reflection out of the screen history filter.
    bool dry = gloss > fGlossCutoff;
    if (testOnly && dry && (!allowFinish || fUseRayReflections <= 0.5)) return 1.0;
    float weight = testOnly ? (dry ? 1.0 : 0.0) : DryReflectionWeight(gloss);

    // Reject partial mask coverage below the cutoff before sampling either
    // normal or ID. Match FinishGlossBound in dxrflags.hlsli.
    float mask = saturate((spec.x - verticalFinish.y) * verticalFinish.z);
    float bound = lerp(gloss, verticalFinish.w, mask);
    bool finish = allowFinish && gloss >= verticalFinish.x && bound > max(gloss, fGlossCutoff);
    float maxWet = 0.0;
    [branch] if (fWetness > 0.0)
    {
        // The film is weaker than a puddle. A sign test needs only the
        // lower edge of the ramp and the minimum upward normal component.
        maxWet = testOnly ? (gloss > 0.2 ? 1.0 : 0.0) :
            fWetness * (0.35 * smoothstep(0.2, 0.46, gloss));
    }
    [branch] if (finish || maxWet > weight)
    {
        float z = GBufferNormalWorld(uv).z;
        // A vertical coating and upward film cannot occupy the same pixel.
        [branch] if (finish && abs(z) < 0.15)
        {
            // Defer the ID test. The resolve also needs this material
            // for vehicle radiance and cloud ownership.
            finishGloss = bound;
            return weight;
        }
        if (testOnly) return dry || (maxWet > 0.0 && z > 0.75) ? 1.0 : 0.0;
        float wet = maxWet * smoothstep(0.75, 0.9, z);
        wetOnly = saturate(wet - weight);
        weight = max(weight, wet);
    }
    return weight;
}

bool SSRReceiver(float2 uv, out float rawDepth, bool allowFinish, out float finishGloss)
{
    float wetOnly, gloss;
    float weight = SSRSurfaceWeight(uv, wetOnly, rawDepth, gloss, true, allowFinish, finishGloss);
    [branch] if (finishGloss > 0.0)
    {
        if (tex2Dlod(SkinIDTex, float4(uv, 0, 0)).r < 0.5 / 255.0) return true;
        finishGloss = 0.0;
    }
    return weight > 0.0;
}

bool SSRReceiver(float2 uv, out float rawDepth, bool allowFinish)
{
    float finishGloss;
    return SSRReceiver(uv, rawDepth, allowFinish, finishGloss);
}

bool SSRReceiver(float2 uv)
{
    float rawDepth;
    return SSRReceiver(uv, rawDepth, true);
}

// A reflection for rays hidden behind something well nearer the camera than the reflecting
// surface, the player standing in front of a car, from last frame's scene just past his outline
// along the ray's path. Rays to the road hidden behind him cut a hole of his shape into the car
// beside him. weight is 0 where it does not apply: above the horizon, where the game's own map
// shows the sky, and for rays nothing nearer hid, which NeighbourFill takes.
float3 ScreenFallback(float3 C, float3 n, out float weight)
{
    weight = 0.0;
    ReflectionRay ray;
    if (!SetupReflectionRay(C, n, ray)) return 0.0;
    float3 R = ray.direction;
    float worldZ = R.x * vec4WaterToView[0].z + R.y * vec4WaterToView[1].z + R.z * vec4WaterToView[2].z;
    weight = 1.0 - saturate(worldZ * 5.0); // deferred_lighting's own horizon fade
    if (weight <= 0.0)
        return 0.0;

    // Where the ray went behind the player on its way across the screen, what it would have
    // reached is most likely what lies just past his outline along the same path: the lit road
    // the rays beside his figure hit. The road next to the car lies in its shadow, and taken
    // from there the figure showed darker than the rest of the door.
    bool behind = false;
    float2 endUV = lerp(ray.uv0, ray.uv1, ray.tEnd);
    int past = 0;
    [loop] [fastopt]
    for (int k = 1; k <= 24; ++k)
    {
        float2 pathUV = lerp(ray.uv0, endUV, k / 24.0);
        float rawDepth = tex2Dlod(DepthTex, float4(pathUV, 0, 0)).r;
        // A gap past a foreground silhouette can expose sky. Leave it
        // to the environment instead of projecting it onto a wall.
        if (rawDepth >= 0.9999)
        {
            if (behind) break;
            continue;
        }
        float pathZ = DecodeDepth(rawDepth);
        if (pathZ < C.z * 0.7)
        {
            behind = true;
            past = 0;
            continue;
        }
        if (!behind)
            continue;
        // Not the first point past his outline: the road there lies in his own shadow,
        // and a pixel of movement puts him there in last frame's scene.
        if (++past < 2)
            continue;
        float3 pathP = ViewPosFromUVZ(pathUV, pathZ);
        float4 pathClip = HistoryClip(pathP);
        float expectedDepth;
        float2 pathHist = SurfaceHistoryUV(pathUV, pathClip, pathZ, expectedDepth);
        if (OutsideViewport(pathHist))
            break;
        if (!HistoryMatches(pathHist, expectedDepth, true, false))
            continue;
        // The cross extends 1% of the screen height. Its centre may
        // belong to the road while an arm still lands on the player.
        float3 c = tex2Dlod(HistoryTex, float4(pathHist, 0, 0)).rgb;
        float taps = 1.0;
        [branch] if (fUsePrevDepth > 0.0)
        {
            float2 r = 0.01 * float2(vec2InvViewportSize.x / vec2InvViewportSize.y, 1.0);
            float tolerance = HistoryDepthTolerance(expectedDepth);
            [loop] for (int j = 0; j < 4; ++j)
            {
                float2 offset = j < 2 ? float2(r.x, 0.0) : float2(0.0, r.y);
                float2 tap = pathHist + (j % 2 == 0 ? offset : -offset);
                if (OutsideViewport(tap)) continue;
                if (abs(PrevLinearDepth(tap) - expectedDepth) > tolerance) continue;
                c += tex2Dlod(HistoryTex, float4(tap, 0, 0)).rgb;
                taps += 1.0;
            }
        }
        // Near enough to what the ray would have hit to take its full weight, as the hits
        // beside it do; at fFallback's 0.8 the figure stayed a shade darker.
        return clamp(c / taps, 0.0, HISTORY_CLAMP) * SSR_SCALE;
    }
    // No point past him: NeighbourFill takes over.
    weight = 0.0;
    return 0.0;
}

// The taps of the fill around a miss, NeighbourFill's and SSRSpread_PS's, turned by an angle and
// shrunk by up to 0.6 of their reach, both different at each pixel and, while the passes
// accumulate, each frame. The same ring at every pixel put a thin reflection, a kerb or a car's
// edge, into the misses around it once for each ring, 9, 18 and 36 pixels off: two or three
// shifted copies beside it. Turned, they fall apart into grain that the smoothing and the
// accumulation take out.
float2 FillAxis(float2 vPos)
{
    float angle = PixelJitter(vPos + vec2NoiseOffset) * 6.2831853;
    float scale = lerp(0.4, 1.0, PixelJitter(vPos.yx + float2(37.0, 11.0) + vec2NoiseOffset));
    float sn, cs;
    sincos(angle, sn, cs);
    return float2(cs, sn) * scale;
}

// Each group of four visits a full ring. FXC lowers an indexed table
// of N offsets to N comparisons per tap on ps_3_0. Rotate with a signed
// swizzle instead, advancing even when the caller rejects this tap.
float2 NextFillOffset(inout float2 axis, float index, bool spread)
{
    float2 nextAxis = float2(-axis.y, axis.x);
    float2 diagonal = axis + nextAxis;
    float2 offset = index < 4.0 ? axis : diagonal * 0.7;
    if (!spread)
        offset = index < 4.0 ? axis * 2.0 : (index < 8.0 ? diagonal * 4.0 : axis * 9.0);
    axis = nextAxis;
    return offset;
}

// Misses among hits, SSRTrace_PS's in SSRResultTex: the reflection of the hits around them, those
// on about the same surface only. A miss next to
// what a car reflects, or among the hits on a door, showed the game's own map there, which holds
// only the sky: a dark rim around the reflection at night and dark grain on the doors. The
// blurred scene around the point a metre and a half along the ray, which filled them before,
// was duller than the reflection around them and dimmed it. Where no hit is near, weight is 0
// and the game's map stays, as it should where SSR finds nothing at all.
float3 NeighbourFill(float2 uv, float2 vPos, float z, out float weight)
{
    float2 axis = FillAxis(vPos);
    float3 sum = 0.0;
    float sumW = 0.0;
    [loop]
    for (float i = 0.0; i < 12.0; i += 1.0)
    {
        float2 tapUV = uv + NextFillOffset(axis, i, false) * vec2InvViewportSize;
        // A clamped edge hit must not count as several neighbours.
        if (OutsideViewport(tapUV)) continue;
        float4 hit = tex2Dlod(SSRResultTex, float4(tapUV, 0, 0));
        if (hit.a <= 0.0) continue;
        float w = hit.a * saturate(1.0 - abs(LinearDepth(tapUV) - z) / (0.05 * z + 0.05));
        // A miss beside the reflection of something standing close to the surface (the player at a car's bonnet) most
        // likely sees what is behind it, not it: filled from such hits the misses around his reflection took its dark
        // colour, a halo of him 9 to 36 pixels wide. Only hits farther along their ray than fFillMinDistance fill.
        [branch]
        if (w > 0.0 && fFillMinDistance > 0.0)
            w *= smoothstep(0.5 * fFillMinDistance, fFillMinDistance, tex2Dlod(SSRHitDistTex, float4(tapUV, 0, 0)).r);
        [branch]
        if (w > 0.0)
        {
            sum += hit.rgb * w;
            sumW += w;
        }
    }
    weight = fNeighbourFill * saturate(sumW / 2.0);
    return sumW > 1e-3 ? sum / sumW : 0.0;
}

// Face the receiver normal towards the camera in either coordinate system.
float3 FaceReceiver(float3 normal, float3 incident)
{
    return dot(normal, incident) > 0.0 ? -normal : normal;
}

float3 ReceiverNormal(float2 uv, float3 C)
{
    float3 n;
    [branch]
    if (fUseGBufferNormals > 0.0)
        n = GBufferNormal(uv);
    else
        n = ReconstructNormal(uv, C);
    return FaceReceiver(n, C);
}

// SSR runs in passes, as one pixel shader it took about a thousand instruction slots where
// ps_3_0 promises 512: SSRTrace_PS marches the rays and reads the history where they hit, into
// a half float target of the same size, colour and confidence as the single pass had them;
// SSRFallback_PS and SSRSpread_PS work out what fills in where the rays found next to nothing
// into another, and SSR_PS puts the two together into the reflection. The march once handed
// on where it hit, for SSR_PS to read the history there; the reflections came out dull.
// The second target gets how far the ray went (SSRHitDistTex), for the accumulation.
struct TraceOutput
{
    float4 colour : COLOR0;
    float4 distance : COLOR1;
};

// MarchDepthTex for SSRTrace_PS's march, drawn at half the full size (vec2InvViewportSize is its
// pixel): the nearest view depth of the four full size pixels under each of its own.
float4 MarchDepth_PS(float2 uv : TEXCOORD0) : COLOR0
{
    float2 r = 0.25 * vec2InvViewportSize;
    float a = tex2Dlod(DepthTex, float4(uv - r, 0, 0)).r;
    float b = tex2Dlod(DepthTex, float4(uv + r, 0, 0)).r;
    float c = tex2Dlod(DepthTex, float4(uv + float2(r.x, -r.y), 0, 0)).r;
    float d = tex2Dlod(DepthTex, float4(uv + float2(-r.x, r.y), 0, 0)).r;
    // The log depth grows with the view depth, so its smallest is the nearest.
    return DecodeDepth(min(min(a, b), min(c, d)));
}

// The helper skips a full-resolution DXR pixel based on the alpha of
// its half-size guide cell. Averaging confidence can hide an SSR miss.
float TraceConfidence(float2 uv)
{
    return tex2Dlod(SSRResultTex, float4(uv, 0, 0)).a;
}

float4 SSRGuide_PS(float2 vPos : VPOS) : COLOR0
{
    float2 stepUV = vec2RayReflectionInvSize;
    float2 uv = (floor(vPos) * 2.0 + 0.5) * stepUV;
    float2 dx = float2(stepUV.x, 0.0);
    float2 dy = float2(0.0, stepUV.y);
    float confidence = min(min(TraceConfidence(uv), TraceConfidence(uv + dx)),
                           min(TraceConfidence(uv + dy), TraceConfidence(uv + stepUV)));

    // SsrGuideAxis clamps the unpaired last pixel into the last cell.
    // The third sample belongs here only if the fourth lies off screen.
    float2 third = uv + 2.0 * stepUV;
    bool extraX = third.x < 1.0 && third.x + stepUV.x > 1.0;
    bool extraY = third.y < 1.0 && third.y + stepUV.y > 1.0;
    [branch] if (extraX)
        confidence = min(confidence, min(TraceConfidence(uv + 2.0 * dx), TraceConfidence(third - dy)));
    [branch] if (extraY)
        confidence = min(confidence, min(TraceConfidence(uv + 2.0 * dy), TraceConfidence(third - dx)));
    [branch] if (extraX && extraY)
        confidence = min(confidence, TraceConfidence(third));
    // Coverage stays in alpha. The helper validates this corner's
    // position and normal before borrowing puddle and film coverage.
    if (wetReflectionScale.z > 0.0)
        return float4(tex2Dlod(WetMaskTex,float4(uv,0,0)).rg,-2.0,confidence);
    return float4(0.0, 0.0, 0.0, confidence);
}

// Depth is stored in alpha. Filter colour only over the same pane so
// neither the clear background nor a second window bleeds across its edge.
float4 PaneTap(float2 uv, float depth, float tolerance)
{
    float4 tap = tex2Dlod(VehicleGlassTex, float4(uv, 0, 0));
    float valid = tap.a > 0.0 && abs(tap.a - depth) <= tolerance ? 1.0 : 0.0;
    return float4(tap.rgb, 1.0) * valid;
}

float4 FilterPane(float2 uv, float depth, float tolerance)
{
    float2 texel = vec2RayReflectionInvSize; // replay always uses full resolution
    float2 f = frac(uv / texel - 0.5);
    float2 a = uv - texel * f;
    float2 b = a + texel;
    return lerp(lerp(PaneTap(a,depth,tolerance), PaneTap(float2(b.x,a.y),depth,tolerance), f.x),
                lerp(PaneTap(float2(a.x,b.y),depth,tolerance), PaneTap(b,depth,tolerance), f.x), f.y);
}

// Use a continuous depth inside the pane. A point depth snaps a sloping
// windscreen to replay rows even when the final colour is interpolated.
float PaneDepth(float2 uv)
{
    float depth = tex2Dlod(VehicleGlassTex, float4(uv, 0, 0)).a;
    [branch] if (depth <= 0.0) return 0.0;
    float2 texel = vec2RayReflectionInvSize;
    float2 offset = frac(uv / texel) - 0.5;
    float2 stepUV = sign(offset) * texel;
    uv -= offset * texel;
    float3 neighbours = float3(
        tex2Dlod(VehicleGlassTex, float4(uv + float2(stepUV.x,0), 0, 0)).a,
        tex2Dlod(VehicleGlassTex, float4(uv + float2(0,stepUV.y), 0, 0)).a,
        tex2Dlod(VehicleGlassTex, float4(uv + stepUV, 0, 0)).a);
    float2 f = abs(offset);
    float3 weights = float3(f.x * (1.0-f.y), (1.0-f.x) * f.y, f.x * f.y);
    float3 delta = neighbours - depth;
    weights *= step(abs(delta), 0.025 + 0.002 * depth) * step(fNearPlane, neighbours);
    return depth + dot(weights, delta) / ((1.0-f.x) * (1.0-f.y) + dot(weights, float3(1,1,1)));
}

// Forward windows have no opaque depth. Follow the reflected ray from
// vehicle paint through last frame's glass, up to the nearest opaque blocker.
// The receiver's motion approximates its own windscreen's displacement.
float4 VehicleGlass_PS(float2 uv : TEXCOORD0, float2 vPos : VPOS) : COLOR0
{
    if (!VehicleMaterial(tex2Dlod(SkinIDTex, float4(uv, 0, 0)).r)) return 0.0;
    float rawDepth;
    if (!SSRReceiver(uv, rawDepth, false)) return 0.0;
    float3 C = ReconstructViewPos(vPos, DecodeDepth(rawDepth));
    float dist = length(C);
    if (dist >= 35.0) return 0.0;
    bool cameraOnly;
    float4 receiver = HistoryClip(C);
    float2 previousReceiver = TemporalHistoryUV(uv, receiver, cameraOnly);
    if (OutsideViewport(previousReceiver)) return 0.0;
    float2 motion = previousReceiver - HistoryUV(receiver);
    float3 n;
    // Match the DXR paint filter in world space. Keep the centre facing
    // the eye for the origin bias and rotate only the filtered normal.
    [branch] if (fUseGBufferNormals > 0.0)
    {
        float3 centre = FaceReceiver(GBufferNormalWorld(uv), ViewToWorld(C));
        float3 sum = centre * 2.0;
        int taps = fFineReflections > 0.0 && dist < 12.0 ? 8 : 4;
        [loop] for (int k = 0; k < taps; ++k)
        {
            float2 axis = k < 2 ? float2(1,0) : k < 4 ? float2(0,1) : k < 6 ? float2(1,1) : float2(1,-1);
            float2 at = uv + axis * vec2RayReflectionInvSize * (k % 2 == 0 ? 1.0 : -1.0);
            [branch] if (taps == 8)
            {
                if (!VehicleMaterial(tex2Dlod(SkinIDTex, float4(at, 0, 0)).r)) continue;
            }
            float3 tap = GBufferNormalWorld(at);
            float d = dot(tap,centre);
            float w = k < 4 ? 1.0 : 0.5;
            sum += tap * (w * sign(d) * smoothstep(0.9996,0.99995,abs(d)));
        }
        n = normalize(WorldToView(sum));
    }
    else
        n = FaceReceiver(ReconstructNormal(uv, C), C);
    float3 dir = reflect(normalize(C), n);
    // Match the default smooth paint ray in dxrtrace.hlsli. A fixed
    // offset places the windscreen edge at different pixels as we move.
    float bias = lerp(0.022, 0.06, smoothstep(2.0, 12.0, dist));
    float3 start = C + n * max(bias, 0.003 * dist);
    float4 origin = HistoryClip(start);
    float4 stepClip = HistoryDirection(dir);
    float last = 0.0, lastGap = 0.0, bestT = 0.0, bestGap = 1e5;
    float2 bracket = 0.0, gaps = 0.0;
    bool lastValid = false;
    // Hybrid panes can bypass SSR temporal filtering. Keep their samples
    // stable even on the first frame after a cut.
    bool accumulate = fTemporalBlend > 0.0 && fUseRayReflections < 0.5;
    // A pane edge may cut a step before a sign change. Move the interior
    // samples across frames so coverage doesn't snap to fixed distance bands.
    float phase = accumulate && fStepJitter > 0.0 && any(vec2NoiseOffset != 0.0)
        ? PixelJitter(vPos + vec2NoiseOffset) - 0.5 : 0.0;
    [loop] [fastopt]
    for (int i = 1; i <= 24; ++i)
    {
        float u = (float(i) + (i == 24 ? 0.0 : phase)) / 24.0;
        float t = 0.04 + 4.96 * u * u;
        float3 p = start + t * dir;
        float4 old = origin + t * stepClip;
        if (min(p.z, old.w) <= fNearPlane) break;
        float2 at = ViewToUV(p);
        float2 prev = old.xy / old.w * float2(0.5, -0.5) + 0.5 + motion;
        if (any(min(at, prev) <= 0.0) || any(max(at, prev) >= 1.0)) break;
        float paneDepth = PaneDepth(prev);
        float gap = paneDepth - old.w;
        float opaque = LinearDepth(at);
        bool valid = paneDepth > 0.0 && p.z <= opaque + 0.025 + 0.002 * p.z;
        if (valid && abs(gap) < abs(bestGap))
        {
            bestT = t;
            bestGap = gap;
        }
        // A sloping windscreen can cross in either direction. Keep the
        // bracket in ray distance, not in projected depth.
        if (valid && lastValid && gap * lastGap <= 0.0)
        {
            bracket = float2(last,t);
            gaps = float2(lastGap,gap);
            if (abs(lastGap) < abs(gap))
            {
                bestGap = lastGap;
                bestT = last;
            }
            else
            {
                bestGap = gap;
                bestT = t;
            }
            break;
        }
        if (p.z > opaque + 0.06) break;
        lastValid = valid;
        lastGap = gap;
        last = t;
    }
    if (bestT <= 0.0) return 0.0;
    [loop] [fastopt]
    for (int j = 0; j < 5; ++j)
    {
        if (bracket.y <= bracket.x) break;
        // Interpolate the signed depth error and keep the search inside
        // the bracket even when a depth discontinuity biases one endpoint.
        float fraction = abs(gaps.x) / max(abs(gaps.x) + abs(gaps.y), 1e-6);
        float mid = lerp(bracket.x, bracket.y, clamp(fraction, 0.1, 0.9));
        float4 clipPos = origin + mid * stepClip;
        float2 coord = clipPos.xy / clipPos.w * float2(0.5,-0.5) + 0.5 + motion;
        float depth = PaneDepth(coord);
        if (depth <= 0.0) break;
        float gap = depth - clipPos.w;
        if (abs(gap) < abs(bestGap))
        {
            bestGap = gap;
            bestT = mid;
        }
        if (abs(gap) < 0.0001) break;
        if (gap * gaps.x > 0.0)
        {
            bracket.x = mid;
            gaps.x = gap;
        }
        else
        {
            bracket.y = mid;
            gaps.y = gap;
        }
    }
    float4 refined = origin + bestT * stepClip;
    float tolerance = 0.025 + 0.002 * refined.w;
    float3 pointOnRay = start + bestT * dir;
    if (abs(bestGap) > tolerance || pointOnRay.z > LinearDepth(ViewToUV(pointOnRay)) + tolerance) return 0.0;
    float2 pos = refined.xy / refined.w * float2(0.5,-0.5) + 0.5 + motion;
    float4 colour = FilterPane(pos,refined.w + bestGap,tolerance);
    // Temporal accumulation integrates partial coverage at the silhouette.
    float coverage = colour.a * (1.0 - smoothstep(0.5 * tolerance,tolerance,abs(bestGap)));
    float threshold = accumulate ? PixelJitter(vPos.yx + vec2NoiseOffset) : 0.5;
    if (coverage <= threshold) return 0.0;
    return float4(clamp(colour.rgb / max(colour.a,0.001),0.0,HISTORY_CLAMP), bestT);
}

// SSRTrace_PS marks pixels rejected by SSRReceiver in both targets.
// Later passes can skip the depth, specular and normal tests with one
// read. Both targets are half float, so the marker stays negative.
static const float4 kNoSurface = -1.0;
// A replay sees the pane from the camera. Keep its RGB as a fallback,
// but leave the paint pixel available for a ray from the actual receiver.
// The raw trace is point sampled. Only the helper's skip mask is resized.
static const float kPaneFallback = -0.25;
// A facade keeps the original screen confidence for disocclusions. The
// negative range [-1/8,0) excludes both the pane and non-receiver tags.
static const float kFacadeFallback = -0.125;

bool NoSurface(float4 trace)
{
    return trace.a < -0.5;
}

TraceOutput SSRTrace_PS(float2 uv : TEXCOORD0, float2 vPos : VPOS)
{
    TraceOutput o = (TraceOutput)0;
    float rawDepth, finishGloss;
    if (!SSRReceiver(uv, rawDepth, true, finishGloss))
    {
        o.colour = kNoSurface;
        o.distance = kNoSurface;
        return o;
    }
    float3 C = ReconstructViewPos(vPos, DecodeDepth(rawDepth));
    float3 n = ReceiverNormal(uv, C);

    // While accumulating, vec2NoiseOffset moves every pixel's steps on each frame, so the
    // accumulation averages the steps out and fewer of them do.
    float jitter = fStepJitter > 0.0 ? PixelJitter(vPos + vec2NoiseOffset) : 1.0;
    float4 hit = TraceHit(C, n, jitter, fDistanceFade);
    o.distance = hit.z > 0.0 ? hit.w : 0.0;
    [branch]
    if (fUseVehicleGlass > 0.0)
    {
        float4 pane = tex2Dlod(VehicleGlassTex, float4(uv, 0, 0));
        if (pane.a > 0.0 && (hit.z <= 0.0 || pane.a < hit.w * fMaxDistance))
        {
            // Yellow distinguishes forward glass from both opaque depth classes.
            bool debugPane = fDebugMode > 2.5 && fDebugMode < 3.5;
            bool hybrid = fUseRayReflections > 0.5 && !debugPane;
            o.colour = float4(debugPane ? float3(1,1,0) : pane.rgb, hybrid ? kPaneFallback : 1.0);
            // The helper filters the reflected image using its own hit motion.
            o.distance = hybrid ? 0.0 : pane.a / fMaxDistance;
            return o;
        }
    }
    // Debug view 3 (for now): what the ray hit in place of the hit, which SSR_PS passes on, see
    // SSRDebug_PS.
    if (fDebugMode > 2.5 && fDebugMode < 3.5)
    {
        float nearer = gTraceHitZ < C.z - 0.25 ? 1.0 : 0.0;
        o.colour = float4(nearer, 1.0 - nearer, gTraceRayZ < 0.0 ? 1.0 : 0.0, hit.z);
        return o;
    }
    o.colour = HitColour(hit, fReflectionBlur);
    // Only the plateau of SSR_PS's preference ramp is fully ray-owned.
    // DenoiseSurface reads confidence and SSRTemporal_PS reads distance.
    if (fUseRayReflections > 0.5 && finishGloss >= 0.85 && dot(C,C) <= 64.0)
    {
        o.colour.a *= kFacadeFallback;
        o.distance = 0.0;
    }
    return o;
}

// Only rays that found next to nothing are filled in, fully at confidence 0 and not at all from
// kFallbackBelow up. A hit faded only part of the way, at the screen's edge or by distance,
// keeps its own colour over the game's map.
static const float kFallbackBelow = 0.1;

// SSR_PS decodes a facade hit before applying the fill ramp. Test the
// same interval in the raw trace so a faint hit fades into a miss.
// The pane replay and non-receiver tags lie below the lower bound.
bool NeedsScreenFill(float alpha)
{
    return alpha > kFacadeFallback * kFallbackBelow && alpha < kFallbackBelow;
}

// What fills in where SSRTrace_PS's ray in SSRResultTex found next to nothing, ScreenFallback or
// NeighbourFill, and its weight; 0 where neither applies. It follows the ray's path on the screen, which
// SetupReflectionRay works out again.
float4 SSRFallback_PS(float2 uv : TEXCOORD0, float2 vPos : VPOS) : COLOR0
{
    float4 trace = tex2Dlod(SSRResultTex, float4(uv, 0, 0));
    if (!NeedsScreenFill(trace.a))
        return 0.0;
    float z = LinearDepth(uv);
    float weight = 0.0;
    float3 fallback = 0.0;
    [branch]
    if (fFallback > 0.0)
    {
        float3 C = ReconstructViewPos(vPos, z);
        fallback = ScreenFallback(C, ReceiverNormal(uv, C), weight);
    }
    [branch]
    if (weight <= 0.0 && fNeighbourFill > 0.0)
        fallback = NeighbourFill(uv, vPos, z, weight);
    return float4(fallback, weight);
}

// One step of a cascade after SSRFallback_PS: misses still empty or faint take what the last step
// filled in around them, fSpreadRadius pixels out, on about the same surface, a fifth weaker. The
// first step reaches only the hits within nine pixels, and a wider hole, as around what stands
// near a car, kept a dark rim. Weakening with each step leaves the game's own map showing
// through where SSR finds nothing over a wide area. Reads the last step from SSRFallbackTex.
float4 SSRSpread_PS(float2 uv : TEXCOORD0, float2 vPos : VPOS) : COLOR0
{
    float4 own = tex2Dlod(SSRFallbackTex, float4(uv, 0, 0));
    float4 trace = tex2Dlod(SSRResultTex, float4(uv, 0, 0));
    if (own.a >= max(fFallback, fNeighbourFill) * 0.99 || !NeedsScreenFill(trace.a))
        return own;
    float2 axis = FillAxis(vPos);
    float z = LinearDepth(uv);
    float3 sum = 0.0;
    float sumW = 0.0, top = 0.0;
    [loop]
    for (float i = 0.0; i < 8.0; i += 1.0)
    {
        float2 tapUV = uv + NextFillOffset(axis, i, true) * fSpreadRadius * vec2InvViewportSize;
        if (OutsideViewport(tapUV)) continue;
        float4 tap = tex2Dlod(SSRFallbackTex, float4(tapUV, 0, 0));
        if (tap.a <= 0.0) continue;
        float w = tap.a * saturate(1.0 - abs(LinearDepth(tapUV) - z) / (0.05 * z + 0.05));
        sum += tap.rgb * w;
        sumW += w;
        top = max(top, w);
    }
    float a = max(own.a, 0.8 * min(top, saturate(sumW / 2.0)));
    if (sumW <= 1e-3 || a <= own.a)
        return own;
    // own keeps its share, the spread fills up the rest.
    return float4((own.rgb * own.a + sum / sumW * (a - own.a)) / a, a);
}

// Reprojects last frame's DXR reflection result (RayReflectionsTex: HDR rgb, linear view depth in .a)
// with depth-aware 2x2 bilinear filtering and ring-search disocclusion fallback (ported from FEAR).
float4 SampleRayReflections(float2 uv, float3 C, float gloss, float surfaceWeight, float cloudBrightness)
{
    float4 old = HistoryClip(C);
    if (old.w <= 0.01)
        return 0.0;

    float expectedDepth;
    float2 source = SurfaceHistoryUV(uv, old, C.z, expectedDepth);
    // A newly exposed part of the frame has no corresponding texels.
    // Searching from a clamped position stretches the border into it.
    if (OutsideViewport(source))
        return 0.0;
    float3 raySum = 0.0;
    float hitWeight = 0.0;
    float coveredWeight = 0.0;
    float confidence = 1.0;
    float2 invSize = vec2RayReflectionInvSize;

    {
        float2 oldQ = max(0.0, source / invSize - 0.5);
        float2 oldBase = floor(oldQ);
        float2 oldF = frac(oldQ);
        float invTol = rcp(max(0.08, expectedDepth * 0.025));
        static const float2 corners[4] =
        {
            float2(0.0, 0.0), float2(1.0, 0.0), float2(0.0, 1.0), float2(1.0, 1.0)
        };
        [unroll]
        for (int j = 0; j < 4; ++j)
        {
            float2 corner = corners[j];
            // The point-clamp sampler replicates the last row and column.
            float4 s = tex2Dlod(RayReflectionsTex, float4((oldBase + corner + 0.5) * invSize, 0, 0));
            float sDepth = abs(s.a);
            float2 w = lerp(1.0 - oldF, oldF, corner);
            float dw = saturate(1.0 - abs(sDepth - expectedDepth) * invTol);
            float weight = sDepth > 0.0 ? w.x * w.y * dw : 0.0;
            raySum += s.rgb * weight;
            hitWeight += s.a > 0.0 ? weight : 0.0;
            coveredWeight += weight;
        }
    }

    // Disocclusion fallback: search expanding rings for nearest valid DXR texels at matching depth.
    if (coveredWeight <= 0.0)
    {
        float2 centre = clamp(source, invSize, 1.0 - invSize);
        // Keep the environment visible where no depth-compatible history exists.
        float radius = 2.0;
        [loop]
        for (int ring = 1; ring <= 5 && coveredWeight <= 0.0; ++ring)
        {
            float invTol = rcp(max(0.15, expectedDepth * (0.02 + 0.005 * (float)ring)));
            // Keep only two taps unrolled for the ps_3_0 instruction budget.
            // Cover both signs of the axes and diagonals before advancing.
            [loop]
            for (int pair = 0; pair < 4; ++pair)
            {
                float4 dirs = pair < 2 ? float4(1,0,0,1) : float4(0.7,0.7,0.7,-0.7);
                float2 stepUV = (pair == 0 || pair == 2 ? radius : -radius) * invSize;
                [unroll]
                for (int k = 0; k < 2; ++k)
                {
                    float2 tapUV = centre + (k == 0 ? dirs.xy : dirs.zw) * stepUV;
                    if (OutsideRayViewport(tapUV))
                        continue;
                    float4 s = tex2Dlod(RayReflectionsTex, float4(tapUV, 0, 0));
                    float sDepth = abs(s.a);
                    if (sDepth <= 0.0)
                        continue;
                    float w = saturate(1.0 - abs(sDepth - expectedDepth) * invTol);
                    raySum += s.rgb * w;
                    hitWeight += s.a > 0.0 ? w : 0.0;
                    coveredWeight += w;
                }
            }
            radius *= 2.0;
        }
        // Reduce confidence in distant substitutes without darkening their radiance.
        confidence = rcp(1.0 + radius * 0.035);
    }
    // Negative-depth RGB adds glow without blocking the cloud lookup.
    // The host blends one colour and coverage. Calculate the minimum
    // coverage for its 32-unit HDR ceiling once for the whole footprint.
    // Solid taps are already capped at 32, so they cannot raise this floor
    // above their accumulated weight on their own.
    float glowWeight = max(raySum.r,max(raySum.g,raySum.b)) * (1.0 / 32.0);
    // Only negative-depth taps saw open sky. Keep untraced pixels and the clear
    // fraction of each cloud transparent for the game's environment reflection.
    [branch]
    if (cloudBrightness > 0.0 && coveredWeight > hitWeight)
    {
        float3 dir = reflect(normalize(ViewToWorld(C)), GBufferNormalWorld(uv));
        float skyWeight = (coveredWeight - hitWeight) * saturate(dir.z * 5.0);
        // Downward misses keep the game environment. At full gloss all
        // four filter offsets collapse to the bilinear centre sample.
        [branch] if (skyWeight > 0.0)
        {
            float2 cloudUV = 0.5 + 0.5 * dir.xy / (1.0 + dir.z);
            float4 cloud = tex2Dlod(RayCloudTex, float4(cloudUV, 0, 0));
            [branch] if (fFineReflections > 0.0 && fGlossCutoff >= 0.0 && gloss < 1.0)
            {
                // Filter premultiplied light and transmittance together.
                float rough = 1.0 - gloss;
                float2 r = rough * rough * vec2RayCloudOffset;
                cloud = (2.0*cloud + tex2Dlod(RayCloudTex,float4(cloudUV+r,0,0)) +
                    tex2Dlod(RayCloudTex,float4(cloudUV-r,0,0)) +
                    tex2Dlod(RayCloudTex,float4(cloudUV+float2(-r.y,r.x),0,0)) +
                    tex2Dlod(RayCloudTex,float4(cloudUV+float2(r.y,-r.x),0,0))) / 6.0;
            }
            // Gloss boost raises confidence in scene hits. A cloud already
            // has physical coverage. Cancel only the boost above unity before
            // SSR_PS applies surfaceWeight, keeping RGB and opacity paired.
            skyWeight /= max(surfaceWeight, 1.0);
            // RGB already includes opacity. Alpha stores transmittance.
            raySum += cloud.rgb * (skyWeight * cloudBrightness);
            hitWeight += skyWeight * saturate(1.0 - cloud.a);
        }
    }
    hitWeight = max(hitWeight,glowWeight);
    return coveredWeight > 0.0 && hitWeight > 0.0
        ? float4(raySum / hitWeight, saturate(confidence * hitWeight / coveredWeight))
        : 0.0;
}

// The reflection from SSRTrace_PS's hit in SSRResultTex, DXR reflections in RayReflectionsTex
// (SSR first, DXR fills misses), or SSRFallback_PS's straight colour and weight in SSRFallbackTex.
float4 SSR_PS(float2 uv : TEXCOORD0, float2 vPos : VPOS) : COLOR0
{
    float4 hit = tex2Dlod(SSRResultTex, float4(uv, 0, 0));
    // SSRTrace marks non-receivers. With DXR alone the trace is transparent
    // everywhere, so reject those surfaces here before searching history.
    if (NoSurface(hit))
        return 0.0;
    if (fDebugMode > 2.5 && fDebugMode < 3.5)
        return hit;
    float wetOnly, rawDepth, gloss, finishGloss;
    float surfaceWeight = SSRSurfaceWeight(uv, wetOnly, rawDepth, gloss, false, true, finishGloss);
    // Test the facade and vehicle against one material sample. Even a
    // matte pixel may gain a reflection through the vertical finish.
    bool vehicle = false;
    float facade = 0.0;
    bool needVehicle = fVehicleScale != 1.0 || vec2RayCloudBrightness.x != vec2RayCloudBrightness.y;
    [branch] if (finishGloss > 0.0 || (surfaceWeight > 0.0 && needVehicle))
    {
        float id = tex2Dlod(SkinIDTex, float4(uv, 0, 0)).r;
        vehicle = VehicleMaterial(id);
        if (finishGloss > 0.0 && id < 0.5 / 255.0)
        {
            gloss = finishGloss;
            surfaceWeight = DryReflectionWeight(gloss);
            facade = smoothstep(0.78, 0.85, gloss);
        }
    }
    [branch]
    if (surfaceWeight <= 0.0)
        return 0.0;
    float4 r = hit;
    if (r.a < 0.0 && r.a >= kFacadeFallback) r.a /= kFacadeFallback;
    if (fDebugMode < -0.5) r.rgb = float3(0,0,1);
    float2 mask = 0.0;
    [branch]
    if (wetReflectionScale.z > 0.0)
        mask = tex2Dlod(WetMaskTex, float4(uv, 0, 0)).rg;

    // Match ReceiverMask in dxrflags.hlsli. Keep screen fill available
    // wherever the helper could not confirm a receiver.
    float4 dxr = 0.0;
    float preferRay = 0.0;
    [branch]
    if (HasCurrentRayFrame(r.a < 0.85 || facade > 0.0))
    {
        float3 C = ReconstructViewPos(vPos, DecodeDepth(rawDepth));
        float distanceToEye = length(C);
        float nearWeight = 1.0 - smoothstep(35.0, 45.0, distanceToEye);
        // Match NeedsFacadeRay. A reflected wall can cross eye level
        // without changing its lighting source.
        preferRay = facade * (1.0 - smoothstep(8.0, 12.0, distanceToEye));
        [branch]
        if (nearWeight > 0.0 && (r.a < 0.85 || preferRay > 0.0))
        {
            dxr = SampleRayReflections(uv, C, gloss, surfaceWeight,
                vehicle ? vec2RayCloudBrightness.y : vec2RayCloudBrightness.x);
            dxr.a *= nearWeight;
        }
    }
    // A pane replay already contains the transmitted scene. Blend complete
    // colours by reprojection confidence, keeping the replay on disocclusion.
    // Leave headroom for vehicle lens emission above the ordinary sample cap.
    dxr.rgb = clamp(dxr.rgb, 0.0, 32.0);
    if (r.a == kPaneFallback)
        r = float4(lerp(r.rgb, dxr.rgb, dxr.a), 1.0);
    float screenFill = lerp(1.0, mask.x, saturate(dxr.a));
    [branch]
    if (screenFill > 0.0 && max(fFallback, fNeighbourFill) > 0.0 && r.a < kFallbackBelow)
    {
        float4 fallback = tex2Dlod(SSRFallbackTex, float4(uv, 0, 0));
        float fill = screenFill * fallback.a * (1.0 - r.a) * saturate(1.0 - r.a / kFallbackBelow);
        float a = r.a + fill;
        r.rgb = a > 1e-4 ? (r.rgb * r.a + fallback.rgb * fill) / a : 0.0;
        r.a = a;
    }
    [branch]
    if (dxr.a > 0.0 && (r.a < 1.0 || preferRay > 0.0))
    {
        // Crossfade the two coverage orders. A missing ray keeps the full
        // screen sample, including after camera cuts and disocclusions.
        float residual = (1.0 - r.a) * (1.0 - smoothstep(0.60, 0.85, r.a));
        float fill = dxr.a * lerp(residual, 1.0, preferRay);
        float keep = r.a * (1.0 - dxr.a * preferRay);
        float a = keep + fill;
        r.rgb = a > 1e-4 ? (r.rgb * keep + dxr.rgb * fill) / a : 0.0;
        r.a = a;
    }
    // On wet ground the game's reflection strength, which deferred_lighting multiplies SSR by,
    // is that of dry asphalt, so the reflection is drawn brighter there.
    float wetPeak = max(r.r, max(r.g, r.b));
    float wetBoost = (fWetGroundBoost - 1.0) * wetOnly;
    // Car bodies (material category 2: the ID less its 128 and 8 bits): deferred_lighting scales the reflection by
    // 10 x max(c39.w, c155.y), which SSR's scene light does not need. With Vehicle Paint's gloss SSR
    // shows in full on clean paint, and at night lamp-lit poles and walls turned roofs white.
    if (vehicle) r.rgb *= fVehicleScale;
    [branch]
    if (any(mask > 0.0))
    {
        // Keep more sky at grazing angles. The deferred pass already scales
        // specular intensity, so use only a gentle Fresnel modulation here.
        float3 view = normalize(float3((vPos + 0.5) * vec4ProjInfo.xy + vec4ProjInfo.zw, 1.0));
        float grazing = 1.0 - saturate(abs(dot(view, GBufferNormal(uv))));
        float fresnel = grazing * grazing * grazing * grazing * grazing;
        // Preserve contrast through the midtones. Compress only HDR peaks
        // with a common RGB scale so reflected signs retain their hue.
        float attenuation = (1.0 - 0.25 * fresnel) * (1.0 - smoothstep(1.0, 3.0, wetPeak));
        float film = wetReflectionScale.y * (1.0 - 0.40 * attenuation);
        float puddle = wetReflectionScale.x * (1.0 - 0.20 * attenuation) /
            (1.0 + 0.15 * max(wetPeak - 2.0, 0.0));
        r.rgb *= lerp((1.0 + wetBoost) * lerp(1.0, film, mask.y), puddle, mask.x);
    }
    else
        r.rgb *= 1.0 + wetBoost;
    r.rgb *= max(fIntensity, 1.0);
    // Apply strengths below one after the gloss weight is clamped. Gloss boost can make surfaceWeight exceed one;
    // multiplying before the clamp let bright puddles and paint reach full reflection even at a reduced intensity.
    return float4(r.rgb, saturate(r.a * surfaceWeight) * min(fIntensity, 1.0));
}

// One grid of the rain's rings on open water, as water_rain_rings.patch draws them in the game's
// water shader (the same cells, hash, times and profile), so this reflection ripples with the
// game's: a drop in each cell at its own time, its ring running out to 0.4 of the cell and fading.
float2 WaterRingGrid(float2 p, float cell, float rate, float seed)
{
    float2 q = p / cell + seed;
    float2 id = floor(q);
    float h = frac(52.9829178 * frac(dot(id, float2(0.0671105608, 0.00583714992))));
    float h2 = frac(52.9829178 * frac(dot(id + 17.0, float2(0.0671105608, 0.00583714992))));
    float2 d = frac(q) - (0.5 + (float2(h, h2) - 0.5) * 0.3);
    float r = sqrt(max(dot(d, d), 0.001));
    float phase = frac(vec4WaterRings.y * rate + h);
    float x = (r - 0.4 * phase) * cell;
    return d / r * (x * exp(-100.0 * x * x) * (1.0 - phase) * (1.0 - phase));
}

float3 WaterNormal(float2 worldXY, float distSq, out float2 normalXY)
{
    float near = max(1.0 - distSq * 0.0004, 0.0);

    // SurfaceTex uses level zero. Implicit gradients moved all three
    // reads ahead of the water coverage test, even in the guide pass.
    float2 slope = (tex2Dlod(SurfaceTex, float4(worldXY * 0.002, 0, 0)).zw - 0.5) * 0.0512 * (1.0 - near);
    slope += (tex2Dlod(SurfaceTex, float4(worldXY * 0.01, 0, 0)).zw - 0.5) * 1.024;
    [branch] if (near > 0.0)
        slope += (tex2Dlod(SurfaceTex, float4(worldXY * 0.0454545468, 0, 0)).zw - 0.5) * 0.465454549 * near;
    slope *= fWaterNormalStrength;

    [branch]
    if (vec4WaterRings.x > 0.0)
    {
        float fade = saturate(sqrt(distSq) * vec4WaterRings.z + vec4WaterRings.w);
        [branch] if (fade > 0.0)
        {
            float2 rings = WaterRingGrid(worldXY, 1.0, 0.7, 0.0) + WaterRingGrid(worldXY, 1.37, 0.57, 5.3) +
                           WaterRingGrid(worldXY, 0.83, 0.86, 11.7);
            slope += rings * 7.0 * vec4WaterRings.x * fade;
        }
    }

    float3 nWorld = normalize(float3(slope, 1.0));
    normalXY = nWorld.xy;

    return WorldToView(nWorld);
}

float4 WaterSample(float2 uv, float2 vPos, bool traceSSR, out float4 guide)
{
    guide = 0.0;
    // The water plane extends under everything, including tunnels below water level, so
    // only reflect where the game actually drew water this frame.
    float3 diff = abs(tex2Dlod(PostWaterTex, float4(uv, 0, 0)).rgb - tex2Dlod(PreWaterTex, float4(uv, 0, 0)).rgb);
    [branch] if (max(diff.r, max(diff.g, diff.b)) < 1e-4)
        return 0.0;

    float3 dir = float3((vPos + 0.5f) * vec4ProjInfo.xy + vec4ProjInfo.zw, 1.0);

    float denom = dot(vec4WaterPlane.xyz, dir);
    if (abs(denom) < 1e-6)
        return 0.0;

    float t = -vec4WaterPlane.w / denom;

    if (t <= 0.0 || t >= LinearDepth(uv))
        return 0.0;

    float3 C = dir * t;

    float2 worldXY = float2(dot(vec4WaterWorldX.xyz, C) + vec4WaterWorldX.w,
                            dot(vec4WaterWorldY.xyz, C) + vec4WaterWorldY.w);

    float2 normalXY;
    float3 n = WaterNormal(worldXY, dot(C, C), normalXY);
    guide = float4(normalXY, t, 0.0);
    if (!traceSSR) return 0.0;
    n = (dot(n, C) > 0.0) ? -n : n;

    float4 r = HitColour(TraceHit(C, n, 1.0, 0.0), fWaterBlur);

    // DXR fills by SSR confidence, independent of how reflective the water is.
    // Match TraceWater's Fresnel response when replacing the original reflection.
    guide.a = saturate(r.a * fWaterIntensity);
    float cosine = saturate(dot(-normalize(C), n));
    float fresnel = 0.0204 + 0.9796 * pow(1.0 - cosine, 5.0);
    return float4(r.rgb, guide.a * fresnel);
}

float4 SSRWater_PS(float2 uv : TEXCOORD0, float2 vPos : VPOS) : COLOR0
{
    float4 ignored;
    return WaterSample(uv, vPos, true, ignored);
}

// ONE / INVSRCALPHA blends premultiplied scene colour and writes the guide
// unchanged over a cleared second target. Scene alpha writes are masked out.
void WaterCapture_PS(float2 uv : TEXCOORD0, float2 vPos : VPOS,
                     out float4 scene : COLOR0, out float4 guide : COLOR1)
{
    float4 r = WaterSample(uv, vPos, true, guide);
    scene = float4(r.rgb * r.a, r.a);
}

float4 WaterGuide_PS(float2 uv : TEXCOORD0, float2 vPos : VPOS) : COLOR0
{
    float4 guide;
    WaterSample(uv, vPos, false, guide);
    return guide;
}

// SSR debug view (graphics menu). Built right after the SSR pass, while the G-buffer is intact,
// and shown over the finished frame, so tone mapping and exposure do not change the colours.
//   1: what SSR hands to deferred_lighting, the reflected colour times its confidence
//   2: where rays go: green a hit (brightness is confidence), red a glossy pixel whose ray
//      found nothing, dark blue a matte pixel that is not traced, black the sky
//   3: surface normals, left half rebuilt from depth (what SSR uses), right half from the
//      G-buffer
//   4: green what SSR found and the game shows, red what SSR found but deferred_lighting
//      fades out, because it keeps reflections only when they point above the horizon
//   6: car glass, drawn by the patched glass shaders themselves: green a hit, red a miss,
//      blue how much the fade for reflections pointing back at the camera keeps
//   7: contact shadows alone, white lit, black shadowed
//   8: indirect light alone
//   5: _DEFERRED_GBUFFER_2_ as stored: red specular intensity, green gloss, blue the
//      reflection strength deferred_lighting uses; see SSRSurfaceWeight

float4 SSRDebug_PS(float2 uv : TEXCOORD0, float2 vPos : VPOS) : COLOR0
{
    // As many white squares in the top left corner as the mode number, so screenshots say
    // which view they show.
    float2 cell = floor(vPos / 24.0);
    float2 inCell = frac(vPos / 24.0);
    if (cell.y == 0.0 && cell.x < fDebugMode && all(inCell > 0.2) && all(inCell < 0.8))
        return float4(1.0, 1.0, 1.0, 1.0);

    float4 ssr = tex2Dlod(SSRResultTex, float4(uv, 0, 0));

    // 8: indirect light alone (SSRResultTex holds it in this mode)
    if (fDebugMode > 7.5)
        return float4(ssr.rgb, 1.0);

    // 7: contact shadows, white lit, black shadowed (SSRResultTex holds them in this mode)
    if (fDebugMode > 6.5)
        return float4((1.0 - ssr.xxx), 1.0);
    float rawDepth = tex2Dlod(DepthTex, float4(uv, 0, 0)).r;
    bool sky = rawDepth >= 0.9999;

    if (fDebugMode < 1.5)
        return float4(ssr.rgb * ssr.a, 1.0);

    if (fDebugMode < 2.5)
    {
        if (sky)
            return float4(0.0, 0.0, 0.0, 1.0);
        if (!SSRReceiver(uv))
            return float4(0.0, 0.0, 0.25, 1.0);
        if (ssr.a <= 0.0)
            return float4(0.6, 0.0, 0.0, 1.0);
        return float4(0.0, 0.2 + 0.8 * ssr.a, 0.0, 1.0);
    }

    if (fDebugMode > 4.5)
    {
        if (sky)
            return float4(0.0, 0.0, 0.0, 1.0);
        return float4(saturate(tex2Dlod(SpecularTex, float4(uv, 0, 0)).xyz), 1.0);
    }

    float3 C = ViewPosFromUVZ(uv, DecodeDepth(rawDepth));

    // 3 (for now): what each ray hit, which SSR_PS writes in place of the colour, read before
    // smoothing and accumulation. Red: something nearer the camera than the surface reflecting
    // it, green: something farther; blue added where the ray heads towards the camera; brighter
    // the more the hit counts. Yellow is vehicle glass. Black a miss, dark grey an untraced surface.
    if (fDebugMode < 3.5)
    {
        if (sky)
            return float4(0.0, 0.0, 0.0, 1.0);
        if (!SSRReceiver(uv))
            return float4(0.12, 0.12, 0.12, 1.0);
        if (ssr.a <= 0.0)
            return float4(0.0, 0.0, 0.0, 1.0);
        return float4(ssr.rgb * (0.25 + 0.75 * ssr.a), 1.0);
    }

    if (sky || ssr.a <= 0.0)
        return float4(0.0, 0.0, 0.0, 1.0);
    float3 V = normalize(ViewToWorld(C));
    float3 R = reflect(V, GBufferNormalWorld(uv));
    float fade = saturate(R.z * 5.0); // deferred_lighting's own horizon fade
    return float4(ssr.a * (1.0 - fade), ssr.a * fade, 0.0, 1.0);
}

// In pairs opposite each other, so the blur takes as much from every side and moves nothing. The Poisson
// disk before leaned 6% of the radius up: indirect light gathers last frame's scene, which holds last frame's
// smoothed indirect light, and the lean added up frame after frame into noise flowing up the screen.
static const float2 DenoiseOffsets[12] =
{
    float2(-0.326, -0.406), float2( 0.326,  0.406),
    float2(-0.840, -0.074), float2( 0.840,  0.074),
    float2(-0.696,  0.457), float2( 0.696, -0.457),
    float2(-0.203,  0.621), float2( 0.203, -0.621),
    float2( 0.962, -0.195), float2(-0.962,  0.195),
    float2( 0.473, -0.480), float2(-0.473,  0.480)
};

float DenoiseDepthWeight(float2 tap, float centreZ)
{
    return saturate(1.0 - abs(LinearDepth(tap) - centreZ) / (centreZ * 0.02));
}

float DenoiseSpatialWeight(float2 offset)
{
    return exp(-dot(offset, offset) * 2.0);
}

float DenoiseWeight(float2 tap, float2 offset, float centreZ)
{
    return DenoiseSpatialWeight(offset) * DenoiseDepthWeight(tap, centreZ);
}

// At radius one the point-sampled colour taps land on the centre and
// these four neighbours. Half-size passes retain all twelve depth taps.
static const float2 DenoiseAxis[4] = { float2(-1, 0), float2(1, 0), float2(0, -1), float2(0, 1) };

float4 UnitCrossWeights(float2 uv, out float centreWeight, bool fullGrid)
{
    float centreZ = LinearDepth(uv);
    centreWeight = 1.0;
    float4 weights = 0.0;
    [unroll]
    for (int j = 0; j < 12; ++j)
    {
        float2 offset = DenoiseOffsets[j];
        float w = DenoiseSpatialWeight(offset);
        if (!fullGrid) w *= DenoiseDepthWeight(uv + offset * vec2InvViewportSize, centreZ);
        // Constant after unrolling. No offset rounds to a diagonal.
        float2 pixel = round(offset);
        if (all(pixel == 0.0)) centreWeight += w;
        else weights += w * saturate(float4(-pixel.x, pixel.x, -pixel.y, pixel.y));
    }
    if (fullGrid)
    {
        // The centre always has depth weight one.
        [unroll]
        for (int k = 0; k < 4; ++k)
            weights[k] *= DenoiseDepthWeight(uv + DenoiseAxis[k] * vec2InvViewportSize, centreZ);
    }
    return weights;
}

// At two full-size texels the first eight offsets cover every distinct
// point. Fold the last four spatial weights into those points at compile
// time. Colour and depth have matching point samplers on this grid.
float FullDenoiseWeight(float2 uv, float2 offset, float centreZ)
{
    float2 pixel = round(2.0 * offset);
    float w = DenoiseSpatialWeight(offset);
    [unroll]
    for (int k = 8; k < 12; ++k)
        if (all(round(2.0 * DenoiseOffsets[k]) == pixel))
            w += DenoiseSpatialWeight(DenoiseOffsets[k]);
    return w * DenoiseDepthWeight(uv + pixel * vec2InvViewportSize, centreZ);
}

// Each pixel decides on its own whether its ray hit and where, so neighbours on a car panel
// pick slightly different points and the reflection looks grainy. A small depth aware blur,
// in premultiplied form so misses (alpha 0) neither darken the colour nor bleed a halo, and
// weighted by depth so a bonnet does not pick up the road behind it. Contact shadows and
// indirect light (fDenoiseSSROnly 0) are plain values, alpha included: indirect light keeps
// the share of the ambient it replaces there.
float4 DenoiseSurface(float2 uv, bool unitRadius, bool fullGrid)
{
    // The point sampler holds the original trace for both SSR modes.
    // The non-receiver sentinel already encodes the depth, gloss and wetness test.
    float confidence = 0.0;
    [branch]
    if (fDenoiseSSROnly > 0.0)
    {
        float4 trace = tex2Dlod(SSRFallbackTex, float4(uv, 0, 0));
        if (NoSurface(trace)) return 0.0;
        confidence = trace.a;
    }

    float4 centre = tex2Dlod(SSRResultTex, float4(uv, 0, 0));
    // A native HDR peak can be narrower than this kernel.
    if (fDenoiseSSROnly > 0.0 && max(centre.r, max(centre.g, centre.b)) > HISTORY_CLAMP)
        return centre;
    // On a miss the helper already filtered the reflection. A second blur
    // dilutes narrow lamps into the surrounding vehicle paint.
    [branch]
    if (HasCurrentRayFrame(fDenoiseSSROnly > 1.5 && confidence <= 0.0 && centre.a > 0.0))
        return centre;
    float2 radius = fDenoiseRadius * vec2InvViewportSize;

    // Where every tap reads what the centre does, the blur gives the centre back, whatever the
    // weights: for contact shadows most of the screen, lit through. Telling that takes the
    // colour taps alone, not the depth of every tap, which is most of what the pass costs.
    // The entry points specialize the loop bounds at compile time.
    const int count = unitRadius ? 4 : fullGrid ? 8 : 12;
    float4 s[12];
    bool same = true;
    [unroll]
    for (int i = 0; i < count; ++i)
    {
        // Keep even the unused arm in bounds when FXC unrolls twelve taps.
        float2 delta = unitRadius ? DenoiseAxis[min(i, 3)] * vec2InvViewportSize : DenoiseOffsets[i] * radius;
        if (fullGrid && !unitRadius) delta = round(2.0 * DenoiseOffsets[i]) * vec2InvViewportSize;
        s[i] = tex2Dlod(SSRResultTex, float4(uv + delta, 0, 0));
        same = same && all(s[i] == centre);
    }
    [branch]
    if (same)
        return centre;

    float centreZ = 0.0, weightSum = 1.0;
    float4 weights = 0.0;
    if (unitRadius) weights = UnitCrossWeights(uv, weightSum, fullGrid);
    else centreZ = LinearDepth(uv);
    float colourWeight = weightSum * (fDenoiseSSROnly > 0.0 ? centre.a : 1.0);
    float4 sum = float4(centre.rgb * colourWeight, colourWeight);
    float alphaSum = weightSum * centre.a;

    [unroll]
    for (int j = 0; j < count; ++j)
    {
        float w = weights[min(j, 3)];
        if (fullGrid && !unitRadius)
            w = FullDenoiseWeight(uv, DenoiseOffsets[j], centreZ);
        else if (!unitRadius)
            w = DenoiseWeight(uv + DenoiseOffsets[j] * radius, DenoiseOffsets[j], centreZ);
        colourWeight = w * (fDenoiseSSROnly > 0.0 ? s[j].a : 1.0);
        sum += float4(s[j].rgb * colourWeight, colourWeight);
        alphaSum += w * s[j].a;
        weightSum += w;
    }

    float a = alphaSum / weightSum;
    float3 colour = sum.a > 1e-4 ? sum.rgb / sum.a : centre.rgb;
    return float4(colour, a);
}

float4 SSRDenoise_PS(float2 uv : TEXCOORD0) : COLOR0
{
    return DenoiseSurface(uv, false, false);
}

float4 SSRDenoiseUnit_PS(float2 uv : TEXCOORD0) : COLOR0
{
    return DenoiseSurface(uv, true, false);
}

float4 SSRDenoiseFullUnit_PS(float2 uv : TEXCOORD0) : COLOR0
{
    return DenoiseSurface(uv, true, true);
}

float4 SSRDenoiseFullTwo_PS(float2 uv : TEXCOORD0) : COLOR0
{
    return DenoiseSurface(uv, false, true);
}

// Contact shadows: a short ray from each pixel towards the sun through the depth buffer. The
// game's sun shadow map is too coarse for the contact between a ped's feet or a car's tyres
// and the ground; this fills that in. The result is occlusion (0 lit, 1 shadowed), so an
// unbound sampler in deferred_lighting changes nothing. It is smoothed spatially, then
// accumulated over frames by ContactTemporal_PS.
float4 ContactShadows_PS(float2 uv : TEXCOORD0, float2 vPos : VPOS) : COLOR0
{
    float rawDepth = tex2Dlod(DepthTex, float4(uv, 0, 0)).r;
    if (rawDepth >= 0.9999 || vec4SunView.w <= 0.0)
        return float4(0.0, 0.0, 0.0, 1.0);
    // GPU grass: its blades sway into each other's rays and its flat flower heads face other ways than their
    // normals, so the shadow flickered on them
    if (fCSGrassGloss > 0.0 && abs(tex2Dlod(SpecularTex, float4(uv, 0, 0)).g * 1023.0 - fCSGrassGloss) < 0.5)
        return float4(0.0, 0.0, 0.0, 1.0);

    float3 C = ViewPosFromUVZ(uv, DecodeDepth(rawDepth));
    if (C.z >= fCSMaxViewDistance)
        return float4(0.0, 0.0, 0.0, 1.0);

    float3 L = vec4SunView.xyz;
    float3 n = ReceiverNormal(uv, C);
    if (dot(n, L) <= 0.0)
        return float4(0.0, 0.0, 0.0, 1.0); // facing away from the sun, the game already darkens it

    // Depth gets coarser with distance, so the start moves further off the surface there;
    // otherwise distant tile seams and kerb edges shadowed themselves as dotted lines.
    float3 P0 = C + n * (0.03 + C.z * 0.005);

    float len = ScreenRayLength(P0.z, L.z, fCSLength);
    if (len <= 0.0)
        return float4(0.0, 0.0, 0.0, 1.0);
    float3 displacement = L * len;

    // While accumulating, vec2NoiseOffset moves every pixel's steps on each frame, so the
    // accumulation averages the steps out instead of keeping one frame's noise.
    float jitter = fStepJitter > 0.0 ? PixelJitter(vPos + vec2NoiseOffset) : 1.0;
    float occlusion = 0.0;
    float prevZ = P0.z;

    [loop]
    for (float i = 0.0; i < CS_STEPS; ++i)
    {
        float t = (i + jitter) / (float) CS_STEPS;
        float3 P = P0 + displacement * t;
        float2 sampleUV = ViewToUV(P);
        if (OutsideRayViewport(sampleUV))
            break;

        // The depth buffer only holds the front of things. Anything a sample lands behind by
        // less than the thickness occludes; the thickness grows by the depth this step covered,
        // so a long step does not jump over a ped.
        float delta = P.z - LinearDepth(sampleUV);
        float thickness = abs(P.z - prevZ) + fCSThickness;
        prevZ = P.z;
        if (delta > 0.0 && delta < thickness)
        {
            occlusion = 1.0 - t * t; // occluders further along the ray cast softer shadows
            break;
        }
    }

    float fade = 1.0 - smoothstep(fCSMaxViewDistance * 0.75, fCSMaxViewDistance, C.z);
    // With the sun grazing the surface the ray runs along it and any seam blocks it; the game's
    // own lighting already darkens such surfaces, so contact shadows fade out there.
    fade *= saturate(dot(n, L) * 5.0);
    return float4(saturate(occlusion * fade * fCSIntensity), 0.0, 0.0, 1.0);
}

bool LightingHistoryUV(float2 uv, float2 vPos, float rawDepth, out float2 prevUV)
{
    float4 clip = HistoryClip(ReconstructViewPos(vPos, DecodeDepth(rawDepth)));
    bool checkDepth;
    prevUV = TemporalHistoryUV(uv, clip, checkDepth);
    return HistoryMatches(prevUV, clip.w, checkDepth, OutsideViewport(prevUV));
}

// Blends this frame's contact shadows (SSRResultTex, after smoothing) with last frame's
// accumulation (SSRAccumTex), taken where the surface was last frame; a shadow lies on its
// surface, so that is where it was. The history is clamped between the least and the most
// shadow of this frame's 3x3 neighbourhood, so the shadow of a ped that walked on cannot stay
// behind him, and it is dropped where last frame's depth shows another surface.
float4 ContactTemporal_PS(float2 uv : TEXCOORD0, float2 vPos : VPOS) : COLOR0
{
    float current = tex2Dlod(SSRResultTex, float4(uv, 0, 0)).r;
    float rawDepth = tex2Dlod(DepthTex, float4(uv, 0, 0)).r;
    if (fTemporalBlend <= 0.0 || rawDepth >= 0.9999)
        return float4(current, 0.0, 0.0, 1.0);

    float lo = current, hi = current;
    [unroll]
    for (int y = -1; y <= 1; ++y)
    {
        [unroll]
        for (int x = -1; x <= 1; ++x)
        {
            if (x == 0 && y == 0)
                continue;
            float s = tex2Dlod(SSRResultTex, float4(uv + float2(x, y) * vec2InvViewportSize, 0, 0)).r;
            lo = min(lo, s);
            hi = max(hi, s);
        }
    }
    // A neighbourhood all alike clamps any history to the current value: lit ground, mostly.
    [branch]
    if (hi <= lo)
        return float4(current, 0.0, 0.0, 1.0);

    float2 prevUV;
    [branch]
    if (!LightingHistoryUV(uv, vPos, rawDepth, prevUV))
        return float4(current, 0.0, 0.0, 1.0);

    float history = clamp(tex2Dlod(SSRAccumTex, float4(prevUV, 0, 0)).r, lo, hi);
    return float4(lerp(current, history, fTemporalBlend), 0.0, 0.0, 1.0);
}

// Blends this frame's SSR (SSRResultTex, after smoothing) with last frame's accumulation
// (SSRAccumTex), taken where the reflected image was last frame: a reflection moves over its
// surface as the camera does, the further its hit the more, and taken where the surface was
// the history left a second, shifted copy of a car or a lamp beside this frame's, which the
// neighbourhood clamp let through on paint reflecting much the same around it. Its image lies
// behind the surface along the view ray, as far as the ray went (SSRHitDistTex); a miss, and
// a surface that moved by itself, keep the surface's own place. The history is clamped to the
// mean of this frame's 3x3 neighbourhood give or take 1.5 times its spread, so it cannot
// bring back what is no longer there, and is dropped where last frame's depth shows another
// surface.
// Blending is premultiplied: a miss (alpha 0) must fade a reflection out, not darken its colour.
// Indirect light (fTemporalAnySurface) blends as it is: its alpha is the share of the ambient
// it replaces, see SSGI_PS.
float4 TemporalPremultiply(float4 c)
{
    return fTemporalAnySurface > 0.0 ? c : float4(c.rgb * c.a, c.a);
}

float4 TemporalResult(float4 c)
{
    return fTemporalAnySurface > 0.0 ? c : float4(c.a > 1e-4 ? c.rgb / c.a : 0.0, c.a);
}

// Debug view 10 (fDebugMode 10, indirect light only): what the accumulation does with each pixel,
// drawn by a second run of SSRTemporal_PS that leaves the real one alone. Red: last frame's light
// dropped because last frame's depth there shows another surface, white: it was off screen; green: kept, darker as the clamp to this frame's
// neighbourhood pulls it further; blue: how noisy this frame's light is around the pixel, its
// spread over its mean. Magenta marks missing history. Yellow marks a
// zero-width clamp in all four channels, including ambient replacement.
bool GIHistoryDebug()
{
    return fTemporalAnySurface > 0.0 && fDebugMode > 9.5;
}

float4 TemporalSpread(float4 mean, float4 sumSquares, bool indirect)
{
    float4 spread = sqrt(max(sumSquares / 9.0 - mean * mean, 0.0));
    // Smoothed GI can be constant across nine pixels while changing
    // between frames. Apply its minimum window before the zero test so
    // rounding a tiny variance to zero cannot switch off accumulation.
    if (indirect)
        spread = max(spread, 0.25 * abs(mean));
    return spread;
}

float4 SSRTemporal_PS(float2 uv : TEXCOORD0, float2 vPos : VPOS) : COLOR0
{
    // A negative hit distance tags non-receivers. GI uses the scene depth instead.
    float hitFraction = 0.0, rawDepth = 0.0;
    [branch]
    if (fTemporalAnySurface > 0.0)
    {
        rawDepth = tex2Dlod(DepthTex, float4(uv, 0, 0)).r;
        if (rawDepth >= 0.9999) return 0.0;
    }
    else
    {
        hitFraction = tex2Dlod(SSRHitDistTex, float4(uv, 0, 0)).r;
        if (hitFraction < -0.5) return 0.0;
    }

    float4 current = TemporalPremultiply(tex2Dlod(SSRResultTex, float4(uv, 0, 0)));
    if (fTemporalBlend <= 0.0)
        return GIHistoryDebug() ? float4(1.0, 0.0, 1.0, 1.0) : TemporalResult(current);
    // Where SSR missed (hitDist <= 0) while DXR reflections are active, the pixel was filled by DXR, which
    // already ran mirror-image temporal reprojection and filtering in the helper: pass it straight through
    // instead of smearing it with surface-reprojected history.
    if (HasCurrentRayFrame(fTemporalAnySurface <= 0.0 && hitFraction <= 0.0))
        return TemporalResult(current);

    float4 m1 = current, m2 = current * current;
    [unroll]
    for (int y = -1; y <= 1; ++y)
    {
        [unroll]
        for (int x = -1; x <= 1; ++x)
        {
            if (x == 0 && y == 0)
                continue;
            float4 s = TemporalPremultiply(tex2Dlod(SSRResultTex, float4(uv + float2(x, y) * vec2InvViewportSize, 0, 0)));
            m1 += s;
            m2 += s * s;
        }
    }
    m1 /= 9.0;
    float4 spread = TemporalSpread(m1, m2, fTemporalAnySurface > 0.0);
    // Flat reflections and all-zero GI still need no history.
    [branch]
    if (all(spread <= 0.0))
        return GIHistoryDebug() ? float4(1.0, 1.0, 0.0, 1.0) : TemporalResult(current);
    float4 lo = m1 - 1.5 * spread, hi = m1 + 1.5 * spread;

    if (fTemporalAnySurface <= 0.0)
        rawDepth = tex2Dlod(DepthTex, float4(uv, 0, 0)).r;
    float3 C = ReconstructViewPos(vPos, DecodeDepth(rawDepth));
    float4 alongView = HistoryDirection(C);
    float4 clip = alongView + vec4ViewToPrevClip[3];
    bool checkDepth;
    float2 prevUV = TemporalHistoryUV(uv, clip, checkDepth);
    // Never pull a newly exposed receiver back into history just because
    // the virtual image behind it still projects inside the old frame.
    bool offScreen = OutsideViewport(prevUV);
    [branch]
    if (!offScreen && checkDepth && hitFraction > 0.0)
    {
        // GI leaves hitFraction at zero. For SSR, extend the view ray in
        // clip space without projecting the receiver a second time.
        float scale = hitFraction * fMaxDistance * rsqrt(dot(C,C));
        prevUV = HistoryUV(clip + alongView * scale);
        offScreen = OutsideViewport(prevUV);
    }
    // The numeric trace needs the raw depth even for off-screen samples.
    // Report view depth, previous depth, expected depth and status bits.
    bool debugHistory = GIHistoryDebug();
    [branch]
    if (debugHistory && fDebugMode > 10.5)
        return float4(C.z, PrevLinearDepth(prevUV), clip.w,
                      (checkDepth ? 1.0 : 0.0) + (offScreen ? 2.0 : 0.0) + (fUseMotion > 0.0 ? 4.0 : 0.0));

    float keep = HistoryMatches(prevUV, clip.w, checkDepth, offScreen) ? fTemporalBlend : 0.0;
    [branch]
    if (debugHistory)
    {
        [branch]
        if (offScreen)
            return float4(1.0, 1.0, 1.0, 1.0);
        static const float3 kLum = float3(0.2126, 0.7152, 0.0722);
        float noise = saturate(dot(spread.rgb, kLum) / max(dot(m1.rgb, kLum), 1e-3));
        float3 h = tex2Dlod(SSRAccumTex, float4(prevUV, 0, 0)).rgb;
        float clamped = saturate(dot(abs(h - clamp(h, lo.rgb, hi.rgb)), kLum) / max(dot(h, kLum), 1e-3));
        return float4(keep > 0.0 ? 0.0 : 1.0, keep > 0.0 ? 1.0 - clamped : 0.0, noise, 1.0);
    }

    [branch]
    if (keep <= 0.0)
        return TemporalResult(current);

    float4 prior = TemporalPremultiply(tex2Dlod(SSRAccumTex, float4(prevUV, 0, 0)));
    // A lamp switching near another bright pixel can fit inside the variance
    // clamp even when its own reflection has disappeared.
    if (fTemporalAnySurface <= 0.0)
    {
        float3 peak = max(current.rgb, prior.rgb);
        float3 change = abs(current.rgb - prior.rgb);
        if (any(min(peak - HISTORY_CLAMP, change - 0.5 * peak) > 0.0)) keep = 0.0;
    }
    float4 history = clamp(prior, lo, hi);
    return TemporalResult(lerp(current, history, keep));
}

// The average of the 4x4 full size pixels around uv, in four bilinear reads (vec2InvViewportSize
// is the half size pixel here). A ray's hit reads last frame's scene where the surface was and this
// frame's diffuse colour where it is; with the camera moving these are a fraction of a pixel apart,
// and on wallpaper stripes or cracked plaster the colour taken back out missed its own stripe, which
// showed as noise wherever temporal AA did not smooth it. Indirect light needs no finer detail.
float3 GIHitBox(sampler2D tex, float2 uv)
{
    float2 r = 0.5 * vec2InvViewportSize;
    return 0.25 * (tex2Dlod(tex, float4(uv + r, 0, 0)).rgb + tex2Dlod(tex, float4(uv - r, 0, 0)).rgb +
                   tex2Dlod(tex, float4(uv + float2(r.x, -r.y), 0, 0)).rgb +
                   tex2Dlod(tex, float4(uv + float2(-r.x, r.y), 0, 0)).rgb);
}

// One bounce of indirect light: rays spread over the hemisphere around the G-buffer normal,
// denser towards the normal (cosine weighted, so each ray counts the same), pick up last
// frame's lit scene where they hit. deferred_lighting adds the result to its ambient term
// before multiplying by albedo, so a red wall tints the white floor next to it. The game's
// ambient stands for the open sky, which a ray that hits something does not see: alpha holds
// the share of rays that hit, weighted as their light, and deferred_lighting takes that share
// (times fGIOcclusion) off the ambient, so the light of the surroundings takes its place. Added
// on top of the full ambient it washed out the contact shadows and barely showed. The history
// holds last frame's indirect light too, so light bounces on from frame to frame, at its true
// strength whatever fGIIntensity is (see fGIFeedback).
float4 SSGI_PS(float2 uv : TEXCOORD0, float2 vPos : VPOS) : COLOR0
{
    float rawDepth = tex2Dlod(DepthTex, float4(uv, 0, 0)).r;
    if (rawDepth >= 0.9999)
        return 0.0;

    float3 C = ReconstructViewPos(vPos, DecodeDepth(rawDepth));
    if (C.z >= fGIMaxViewDistance)
        return 0.0;

    float3 n = ReceiverNormal(uv, C);
    float3 up = (abs(n.z) < 0.999) ? float3(0.0, 0.0, 1.0) : float3(1.0, 0.0, 0.0);
    float3 T = normalize(cross(up, n));
    float3 B = cross(n, T);

    // Off the surface by more with distance, as depth gets coarser; otherwise rays hit the
    // surface they start from and it lights itself.
    float3 P0 = C + n * (0.05 + C.z * 0.003);
    // vec2NoiseOffset moves both on every frame while it accumulates, as for SSR.
    float jitter = PixelJitter(vPos + vec2NoiseOffset);
    float jitter2 = PixelJitter(vPos.yx + float2(17.0, 59.0) + vec2NoiseOffset.yx);
    float3 sum = 0.0;
    float hits = 0.0;

    // Avoid FXC's signed constant reuse in nested fastopt loops with
    // user-selected counts. All supported counts are exact in float.
    [loop]
    for (float r = 0.0; r < GI_RAYS; ++r)
    {
        float u1 = frac(jitter + r * 0.618034);
        float u2 = frac(jitter2 + r * 0.7548777);
        float phi = 6.2831853 * u1;
        float sinTheta = sqrt(u2);
        float3 dir = T * (cos(phi) * sinTheta) + B * (sin(phi) * sinTheta) + n * sqrt(1.0 - u2);

        float len = ScreenRayLength(P0.z, dir.z, fGIRayLength);
        if (len <= 0.0)
            continue;

        float3 displacement = dir * len;
        float prevZ = P0.z;
        [loop]
        for (float i = 0.0; i < GI_STEPS; ++i)
        {
            // Steps grow with the distance, denser next to the surface but reaching the ray's
            // end; with steps growing with its square, most fell within its first fifth, and a
            // wall got nothing from the sunlit pavement a metre or two below.
            float s = (i + jitter) / (float) GI_STEPS;
            float t = s * sqrt(s);
            float3 P = P0 + displacement * t;
            float2 sampleUV = ViewToUV(P);
            if (OutsideRayViewport(sampleUV))
                break;

            float surfaceZ = LinearDepth(sampleUV);
            float delta = P.z - surfaceZ;
            float thickness = abs(P.z - prevZ) + fGIThickness;
            prevZ = P.z;
            if (delta > 0.0 && delta < thickness)
            {
                // Only a surface facing the ray lights it. Next to its start a ray often lands
                // behind the very surface it left, which depth precision puts in its way, and
                // that surface lit itself in its own colour; others it reaches from behind.
                // Such a sample is no hit, and the ray marches on.
                float facingRay = -1.0;
                if (fUseGBufferNormals > 0.0)
                {
                    float3 hitN = GBufferNormal(sampleUV);
                    hitN = (dot(hitN, P) > 0.0) ? -hitN : hitN;
                    facingRay = dot(hitN, dir);
                }
                if (facingRay < -0.1)
                {
                    // The step ends behind the object. Follow the actual hit
                    // surface, including its motion, to the scene we sample.
                    float4 hitClip = HistoryClip(P * (surfaceZ / P.z));
                    // This is a direct radiance sample with no temporal
                    // clamp. Reject an unrelated layer even on a moving hit.
                    float expectedDepth;
                    float2 histUV = SurfaceHistoryUV(sampleUV, hitClip, surfaceZ, expectedDepth);
                    if (HistoryMatches(histUV, expectedDepth, true, OutsideViewport(histUV)))
                    {
                        // Remove the previous frame's gain above unity
                        // before applying the current gain to this bounce.
                        float3 L = GIHitBox(HistoryTex, histUV);
                        [branch]
                        if (fGIFeedback > 0.0)
                            L -= GIHitBox(AlbedoLinearTex, sampleUV) *
                                 tex2Dlod(GIPrevTex, float4(histUV, 0, 0)).rgb * fGIFeedback;
                        L = clamp(L, 0.0, HISTORY_CLAMP);
                        float lum = dot(L, float3(0.2126, 0.7152, 0.0722));
                        L *= min(1.0, fGIMaxBrightness / max(lum, 1e-4));
                        sum += L * (1.0 - t * t); // fades out towards the ray's end, not along it
                        hits += 1.0 - t * t;
                    }
                    break;
                }
            }
        }
    }

    float fade = 1.0 - smoothstep(fGIMaxViewDistance * 0.75, fGIMaxViewDistance, C.z);
    float3 gi = sum * (fGIIntensity * fade / (float) GI_RAYS);
    float occlusion = saturate(hits * fade / (float) GI_RAYS) * fGIOcclusion;
    // deferred_lighting multiplies the ambient by the occlusion in _DEFERRED_GBUFFER_2_ (the
    // game's own and SAO's or GTAO's) and then by what this leaves of it, so a corner both
    // found was darkened twice and the indirect light that should take the ambient's place
    // showed little. Only what the rays find closed in beyond that occlusion is taken off:
    // the ambient left is the smaller of the two instead of their product.
    [branch]
    if (fGIRespectAO > 0.0)
    {
        float ao = tex2Dlod(SpecularTex, float4(uv, 0, 0)).z;
        float open = 1.0 - occlusion;
        occlusion = open < ao ? 1.0 - open / max(ao, 1e-3) : 0.0;
    }
    if (any(gi != gi) || occlusion != occlusion)
        return 0.0;
    return float4(gi, occlusion);
}

// Indirect light and contact shadows, both marched at half size, go through their smoothing, accumulation and
// bringing up to full size together (FusedLightingPasses): each of these passes does for both what
// SSRDenoise_PS, SSRTemporal_PS (fTemporalAnySurface 1) and GIUpsample_PS do for indirect light in SSRResultTex
// and ContactTemporal_PS and ContactUpsample_PS for contact shadows in ContactInTex, into two targets at once,
// and the depths each pass weighs by, most of what it costs, and the history's place are read once for both.
struct GIContactOutput
{
    float4 gi : COLOR0;
    float4 contact : COLOR1;
};

// At one texel the two point samplers see only a cross. Depth is
// full-size, so each of the twelve original positions still has its own
// weight, even when the scene dimensions are odd.
GIContactOutput DenoiseUnitCross(float2 uv, GIContactOutput centre)
{
    float4 gi[4], contact;
    bool giSame = true;
    [unroll]
    for (int i = 0; i < 4; ++i)
    {
        float4 tap = float4(uv + DenoiseAxis[i] * vec2InvViewportSize, 0, 0);
        gi[i] = tex2Dlod(SSRResultTex, tap);
        contact[i] = tex2Dlod(ContactInTex, tap).r;
        giSame = giSame && all(gi[i] == centre.gi);
    }
    bool contactSame = all(contact == centre.contact.r);
    [branch]
    if (giSame && contactSame)
        return centre;

    float centreWeight;
    float4 weights = UnitCrossWeights(uv, centreWeight, false);
    float total = centreWeight + dot(weights, float4(1, 1, 1, 1));
    float4 sum = centre.gi * centreWeight;
    [unroll]
    for (int k = 0; k < 4; ++k)
        sum += weights[k] * gi[k];
    if (!giSame) centre.gi = sum / total;
    if (!contactSame) centre.contact.r = (centre.contact.r * centreWeight + dot(contact, weights)) / total;
    return centre;
}

GIContactOutput GIContactDenoise_PS(float2 uv : TEXCOORD0)
{
    GIContactOutput o;
    o.gi = tex2Dlod(SSRResultTex, float4(uv, 0, 0));
    o.contact = tex2Dlod(ContactInTex, float4(uv, 0, 0));
    [branch]
    if (fDenoiseRadius == 1.0)
        return DenoiseUnitCross(uv, o);
    float2 radius = fDenoiseRadius * vec2InvViewportSize;

    // Each comes back as it is where every tap reads what its centre does, as in SSRDenoise_PS. The taps are not
    // kept for the weighing: twelve of both took more temp registers than ps_3_0 has, and more registers run
    // fewer pixels at once; read again they come from the texture cache. Contact shadows are read for their red
    // alone, all their accumulation and upsampling take.
    bool giSame = true, contactSame = true;
    [loop]
    for (int i = 0; i < 12; ++i)
    {
        float4 tapUV = float4(uv + DenoiseOffsets[i] * radius, 0, 0);
        giSame = giSame && all(tex2Dlod(SSRResultTex, tapUV) == o.gi);
        contactSame = contactSame && tex2Dlod(ContactInTex, tapUV).r == o.contact.r;
        if (!giSame && !contactSame)
            break;
    }
    [branch]
    if (giSame && contactSame)
        return o;

    // SSRDenoise_PS with fDenoiseSSROnly 0: the weighted mean of all four channels
    float centreZ = LinearDepth(uv);
    float4 giSum = o.gi;
    float contactSum = o.contact.r;
    float weightSum = 1.0;
    [loop]
    for (int j = 0; j < 12; ++j)
    {
        float2 tap = uv + DenoiseOffsets[j] * radius;
        float w = DenoiseWeight(tap, DenoiseOffsets[j], centreZ);
        giSum += w * tex2Dlod(SSRResultTex, float4(tap, 0, 0));
        contactSum += w * tex2Dlod(ContactInTex, float4(tap, 0, 0)).r;
        weightSum += w;
    }
    if (!giSame)
        o.gi = giSum / weightSum;
    if (!contactSame)
        o.contact = float4(contactSum / weightSum, 0.0, 0.0, 1.0);
    return o;
}

GIContactOutput GIContactTemporal_PS(float2 uv : TEXCOORD0, float2 vPos : VPOS)
{
    GIContactOutput o;
    float4 gi = tex2Dlod(SSRResultTex, float4(uv, 0, 0));
    float contact = tex2Dlod(ContactInTex, float4(uv, 0, 0)).r;
    o.gi = gi;
    o.contact = float4(contact, 0.0, 0.0, 1.0);
    float rawDepth = tex2Dlod(DepthTex, float4(uv, 0, 0)).r;
    if (rawDepth >= 0.9999)
    {
        o.gi = 0.0;
        return o;
    }

    [branch]
    if (fTemporalBlend <= 0.0 && fContactBlend <= 0.0)
        return o;

    // Both histories follow the same surface. Reject newly exposed pixels
    // before fetching eight neighbours from each of the two targets.
    float2 prevUV;
    [branch]
    if (!LightingHistoryUV(uv, vPos, rawDepth, prevUV))
        return o;

    // The 3x3 neighbourhoods: indirect light's mean and spread, contact shadows' least and most
    float4 m1 = gi, m2 = gi * gi;
    float lo = contact, hi = contact;
    [unroll]
    for (int y = -1; y <= 1; ++y)
    {
        [unroll]
        for (int x = -1; x <= 1; ++x)
        {
            if (x == 0 && y == 0)
                continue;
            float4 tapUV = float4(uv + float2(x, y) * vec2InvViewportSize, 0, 0);
            float4 g = tex2Dlod(SSRResultTex, tapUV);
            m1 += g;
            m2 += g * g;
            float c = tex2Dlod(ContactInTex, tapUV).r;
            lo = min(lo, c);
            hi = max(hi, c);
        }
    }
    m1 /= 9.0;
    float4 spread = TemporalSpread(m1, m2, true);
    // Each output can independently have no history or a zero-width window.
    bool giNow = fTemporalBlend <= 0.0 || all(spread <= 0.0);
    bool contactNow = fContactBlend <= 0.0 || hi <= lo;
    [branch]
    if (giNow && contactNow)
        return o;
    float4 giLo = m1 - 1.5 * spread, giHi = m1 + 1.5 * spread;

    if (!giNow)
        o.gi = lerp(gi, clamp(tex2Dlod(SSRAccumTex, float4(prevUV, 0, 0)), giLo, giHi), fTemporalBlend);
    if (!contactNow)
        o.contact.r = lerp(contact, clamp(tex2Dlod(ContactHistTex, float4(prevUV, 0, 0)).r, lo, hi), fContactBlend);
    return o;
}

// All three techniques use the same four half-resolution texel centres and
// their full-resolution depths. The flags are constants at each entry point.
GIContactOutput UpsampleLighting(float2 uv, bool giEnabled, bool contactEnabled)
{
    GIContactOutput o;
    o.gi = 0.0;
    o.contact = float4(0.0, 0.0, 0.0, 1.0);
    float rawDepth = tex2Dlod(DepthTex, float4(uv, 0, 0)).r;
    if (rawDepth >= 0.9999)
        return o;
    float z = DecodeDepth(rawDepth);
    // Round the reconstructed full dimensions before integer division.
    float2 halfSize = max(floor(0.5 / vec2InvViewportSize + 0.25), 1.0);
    float2 p = uv * halfSize - 0.5;
    float2 f = frac(p);
    float2 base = floor(p);

    float4 giSum = 0.0, nearest = 0.0;
    float giWeightSum = 0.0, nearestDiff = 1e30;
    float contactSum = 0.0, contactWeightSum = 0.0;
    [unroll]
    for (int y = 0; y < 2; ++y)
    {
        [unroll]
        for (int x = 0; x < 2; ++x)
        {
            float2 tapUV = (clamp(base + float2(x, y), 0.0, halfSize - 1.0) + 0.5) / halfSize;
            float bilinear = (x ? f.x : 1.0 - f.x) * (y ? f.y : 1.0 - f.y);
            float diff = abs(LinearDepth(tapUV) - z);
            if (giEnabled)
            {
                float4 gi = tex2Dlod(SSRResultTex, float4(tapUV, 0, 0));
                float wg = bilinear / (1.0 + diff / (0.02 * z + 0.02));
                giSum += gi * wg;
                giWeightSum += wg;
                if (diff < nearestDiff)
                {
                    nearestDiff = diff;
                    nearest = gi;
                }
            }
            if (contactEnabled)
            {
                float wc = bilinear * (saturate(1.0 - diff / (z * 0.02)) + 1e-3);
                float shadow = giEnabled ? tex2Dlod(ContactInTex, float4(tapUV, 0, 0)).r
                                         : tex2Dlod(SSRResultTex, float4(tapUV, 0, 0)).r;
                contactSum += wc * shadow;
                contactWeightSum += wc;
            }
        }
    }

    if (giEnabled)
        o.gi = giWeightSum > 1e-3 ? giSum / giWeightSum : nearest;
    if (contactEnabled)
        o.contact.r = contactSum / max(contactWeightSum, 1e-6);
    return o;
}

float4 ContactUpsample_PS(float2 uv : TEXCOORD0) : COLOR0
{
    return UpsampleLighting(uv, false, true).contact;
}

float4 GIUpsample_PS(float2 uv : TEXCOORD0) : COLOR0
{
    return UpsampleLighting(uv, true, false).gi;
}

GIContactOutput GIContactUpsample_PS(float2 uv : TEXCOORD0)
{
    return UpsampleLighting(uv, true, true);
}

// Light scattering under the skin (separable screen space subsurface scattering, Jimenez et
// al.): once all lights are drawn, the light on skin is blurred with the profile of skin,
// which carries red furthest and green and blue less, along x (SkinScatter_PS) and then y
// (SkinScatterFinal_PS). What is blurred is the light, the lit colour over the diffuse colour,
// which is multiplied back after, so pores, freckles and stubble stay sharp. Skin is where the
// skin shaders, and gta_ped for the HEAD and HAND components (InstallPedSkinHooks), add a quarter
// step to the material ID (shaders/patches/ped_skin_scattering_mask.patch).
// The weights (x, y, z for red, green, blue, each summing to 1) and offsets (w, in half of
// SkinScatteringWidth) are the 17 sample kernel of Jimenez's SeparableSSS for its default skin:
// strength 0.48, 0.41, 0.28, falloff 1.0, 0.37, 0.3.
static const float4 kSkinKernel[17] =
{
    float4(0.536343, 0.624624, 0.748867,  0.000000),
    float4(0.003174, 0.000135, 0.000038, -2.000000),
    float4(0.010039, 0.000915, 0.000276, -1.531250),
    float4(0.014461, 0.003173, 0.001064, -1.125000),
    float4(0.021630, 0.007946, 0.003770, -0.781250),
    float4(0.034732, 0.015109, 0.008720, -0.500000),
    float4(0.057106, 0.028743, 0.017284, -0.281250),
    float4(0.058242, 0.065996, 0.041133, -0.125000),
    float4(0.032446, 0.065672, 0.053282, -0.031250),
    float4(0.032446, 0.065672, 0.053282,  0.031250),
    float4(0.058242, 0.065996, 0.041133,  0.125000),
    float4(0.057106, 0.028743, 0.017284,  0.281250),
    float4(0.034732, 0.015109, 0.008720,  0.500000),
    float4(0.021630, 0.007946, 0.003770,  0.781250),
    float4(0.014461, 0.003173, 0.001064,  1.125000),
    float4(0.010039, 0.000915, 0.000276,  1.531250),
    float4(0.003174, 0.000135, 0.000038,  2.000000),
};

// Material IDs are whole steps of 1/255; skin's is a quarter over.
float SkinMask(float2 uv)
{
    float id = tex2Dlod(SkinIDTex, float4(uv, 0, 0)).r * 255.0;
    return abs(frac(id + 0.5) - 0.75) < 0.125 ? 1.0 : 0.0;
}

float3 SkinAlbedo(float2 uv)
{
    return max(tex2Dlod(AlbedoTex, float4(uv, 0, 0)).rgb, 0.03);
}

// The light on skin, with its view depth in alpha; 0 where there is no skin.
float4 SkinLight_PS(float2 uv : TEXCOORD0) : COLOR0
{
    [branch]
    if (SkinMask(uv) <= 0.0)
        return 0.0;
    return float4(tex2Dlod(SceneTex, float4(uv, 0, 0)).rgb / SkinAlbedo(uv), LinearDepth(uv));
}

float3 SkinTap(float2 uv, float4 centre, float2 stepUV, float4 kernel)
{
    float4 s = tex2Dlod(SkinLightTex, float4(uv + kernel.w * stepUV, 0, 0));
    // Keep light across slopes up to about 75 degrees. Replace another
    // surface (a nose past a cheek) or missing skin with the centre.
    float lateral = abs(kernel.w) * vec4SkinStep.w;
    float away = s.a > 0.0 ? saturate(abs(s.a - centre.a) / (4.0 * lateral + 0.005 + 0.002 * centre.a) - 1.0) : 1.0;
    return kernel.rgb * lerp(s.rgb, centre.rgb, away);
}

// SkinLightTex blurred along vec4SkinStep.xy around centre, its own texel.
float3 SkinBlur(float2 uv, float4 centre)
{
    float2 stepUV = vec4SkinStep.xy / centre.a;
    float3 sum = centre.rgb * kSkinKernel[0].rgb;
    // The host's cutoff is for the outermost tap at two units.
    // Group symmetric taps by radius. Once the wider pair fits inside
    // 0.49 texel, all four point samples have the centre's colour and
    // depth. The kernel indices and folded weights are compile-time constants.
    [unroll]
    for (int i = 1; i <= 7; i += 2)
    {
        float4 a = kSkinKernel[i], b = kSkinKernel[i + 1];
        float4 c = kSkinKernel[16 - i], d = kSkinKernel[17 - i];
        [branch]
        if (i > 1 && centre.a > vec4SkinStep.z * (0.5 * abs(a.w)))
            sum += centre.rgb * (a.rgb + b.rgb + c.rgb + d.rgb);
        else
        {
            sum += SkinTap(uv, centre, stepUV, a);
            sum += SkinTap(uv, centre, stepUV, b);
            sum += SkinTap(uv, centre, stepUV, c);
            sum += SkinTap(uv, centre, stepUV, d);
        }
    }
    return sum;
}

float4 SkinScatter_PS(float2 uv : TEXCOORD0) : COLOR0
{
    float4 centre = tex2Dlod(SkinLightTex, float4(uv, 0, 0));
    // Retain the unblurred light and depth for neighbouring vertical taps.
    [branch]
    if (centre.a <= 0.0 || centre.a > vec4SkinStep.z)
        return centre;
    return float4(SkinBlur(uv, centre), centre.a);
}

// The scene with the scattered light on skin, for the fog pass. fSkinStrength above 1 takes more
// light out of the centre than the profile does, up to 2, where red keeps 7% of its own.
float4 SkinScatterFinal_PS(float2 uv : TEXCOORD0) : COLOR0
{
    float4 scene = tex2Dlod(SceneTex, float4(uv, 0, 0));
    float4 centre = tex2Dlod(SkinLightTex, float4(uv, 0, 0));
    // Preserve the original HDR colour when neither axis scattered light.
    [branch]
    if (centre.a <= 0.0 || centre.a > vec4SkinStep.z)
        return scene;
    return float4(lerp(scene.rgb, SkinBlur(uv, centre) * SkinAlbedo(uv), fSkinStrength), scene.a);
}

// SSR Debug 9: skin in red over the scene in grey, and yellow where the scattering changes the
// scene, full at a quarter; SkinLightTex holds the scene after it, or the scene while it is off.
float4 SkinDebug_PS(float2 uv : TEXCOORD0) : COLOR0
{
    float3 scene = tex2Dlod(SceneTex, float4(uv, 0, 0)).rgb;
    float3 result = tex2Dlod(SkinLightTex, float4(uv, 0, 0)).rgb;
    float l = dot(scene, float3(0.2126, 0.7152, 0.0722));
    float change = saturate(4.0 * dot(abs(result - scene), 1.0) / (dot(scene, 1.0) + 1e-3));
    l = l / (1.0 + l);
    float3 c = SkinMask(uv) > 0.0 ? float3(0.4 + 0.6 * l, 0.1 * l, 0.1 * l) : l.xxx;
    return float4(lerp(c, float3(1.0, 1.0, 0.0), change), 1.0);
}

float4 SSRDebugCopy_PS(float2 uv : TEXCOORD0) : COLOR0
{
    return float4(tex2Dlod(DebugTex, float4(uv, 0, 0)).rgb, 1.0);
}

void FullscreenQuadVS(in float4 iPos : POSITION, in float2 iUV : TEXCOORD0,
                      out float4 oPos : POSITION, out float2 oUV : TEXCOORD0)
{
    oPos = iPos;
    oUV = iUV;
}

// The exterior paraboloid stores z = distance / (1 + distance).
// Linearize before conversion to FP16. A negative distance denotes clear sky.
texture EnvironmentColorTex2D, EnvironmentDepthTex2D;
uniform float fEnvironmentDepthSide; // zero when the two grids have matching texel centres
sampler2D EnvironmentColorTex
{
    Texture = <EnvironmentColorTex2D>;
    AddressU = Clamp;
    AddressV = Clamp;
    MinFilter = LINEAR;
    MagFilter = LINEAR;
    MipFilter = NONE;
};
sampler2D EnvironmentDepthTex
{
    Texture = <EnvironmentDepthTex2D>;
    AddressU = Clamp;
    AddressV = Clamp;
    MinFilter = POINT;
    MagFilter = POINT;
    MipFilter = NONE;
};

texture RayTableTex2D;
sampler2D RayTableTex
{
    Texture = <RayTableTex2D>;
    AddressU = Clamp;
    AddressV = Clamp;
    MinFilter = LINEAR;
    MagFilter = LINEAR;
    MipFilter = NONE;
};
float4 RayTableParams; // world sun XY, radiance units, physical sky share
float3 RayTableClamp;

float4 Environment_PS(float2 uv : TEXCOORD0, float2 pixel : VPOS) : COLOR0
{
    // 16x8 world directions outside the 256x256 stereographic disk.
    // Duplicate the seam. Alpha below -2 distinguishes this from sky (-1).
    [branch] if (RayTableParams.w > 0.0 && pixel.x < 16 && pixel.y < 8)
    {
        float angle = (pixel.x/15.0-0.5)*6.2831853;
        float2 sun = RayTableParams.xy * rsqrt(max(dot(RayTableParams.xy,RayTableParams.xy),1e-8));
        float u = acos(clamp(dot(float2(cos(angle),sin(angle)),sun),-1.0,1.0))*0.318309886;
        float v = 0.5-0.5*pixel.y/7.0;
        float3 rgb = tex2Dlod(RayTableTex,float4(u,v,0,0)).rgb*RayTableParams.z;
        return float4(min(rgb,RayTableClamp),-2.0-RayTableParams.w);
    }
    float z;
    [branch] if (fEnvironmentDepthSide > 0.0)
    {
        // Match the native colour sampler's bilinear footprint. INTZ
        // is point sampled, so a single depth could label a roof as sky.
        float2 p = uv * fEnvironmentDepthSide - 0.5;
        float texel = rcp(max(1.0, fEnvironmentDepthSide));
        float2 lo = (floor(p) + 0.5) * texel;
        float2 hi = (ceil(p) + 0.5) * texel;
        float a = tex2Dlod(EnvironmentDepthTex, float4(lo, 0, 0)).r;
        float b = tex2Dlod(EnvironmentDepthTex, float4(hi.x, lo.y, 0, 0)).r;
        float c = tex2Dlod(EnvironmentDepthTex, float4(lo.x, hi.y, 0, 0)).r;
        float d = tex2Dlod(EnvironmentDepthTex, float4(hi, 0, 0)).r;
        float minZ = min(min(a,b), min(c,d));
        float maxZ = max(max(a,b), max(c,d));
        // Zero cannot pass either sky or geometry reuse. Compare radial
        // distances within 4% in projected space before interpolating.
        if (minZ < 0.999999 && (maxZ >= 0.999999 || maxZ-minZ > 0.04 * minZ * (1.0-maxZ)))
            return 0.0;
        float2 f = frac(p);
        z = lerp(lerp(a,b,f.x), lerp(c,d,f.x), f.y);
    }
    else
        z = tex2Dlod(EnvironmentDepthTex, float4(uv, 0, 0)).r;
    float radial = z >= 0.999999 ? -1.0 : z / max(1.0 - z, 0.0001);
    return float4(tex2Dlod(EnvironmentColorTex, float4(uv, 0, 0)).rgb, radial);
}

technique CaptureEnvironment
{
    pass Pack
    {
        VertexShader = compile vs_3_0 FullscreenQuadVS();
        PixelShader = compile ps_3_0 Environment_PS();
    }
}

technique SSR
{
    pass Trace
    {
        VertexShader = compile vs_3_0 FullscreenQuadVS();
        PixelShader = compile ps_3_0 SSRTrace_PS();
    }
    pass Fallback // SSRResultTex2D: the trace pass's target
    {
        VertexShader = compile vs_3_0 FullscreenQuadVS();
        PixelShader = compile ps_3_0 SSRFallback_PS();
    }
    pass Spread // SSRResultTex2D: the trace pass's target, SSRFallbackTex2D the last fill
    {
        VertexShader = compile vs_3_0 FullscreenQuadVS();
        PixelShader = compile ps_3_0 SSRSpread_PS();
    }
    pass Resolve // SSRResultTex2D: the trace pass's target, SSRFallbackTex2D the last fill
    {
        VertexShader = compile vs_3_0 FullscreenQuadVS();
        PixelShader = compile ps_3_0 SSR_PS();
    }
    pass MarchDepth // into a half size R32F target, before the trace
    {
        VertexShader = compile vs_3_0 FullscreenQuadVS();
        PixelShader = compile ps_3_0 MarchDepth_PS();
    }
    pass VehicleGlass
    {
        VertexShader = compile vs_3_0 FullscreenQuadVS();
        PixelShader = compile ps_3_0 VehicleGlass_PS();
    }
    pass Coverage
    {
        VertexShader = compile vs_3_0 FullscreenQuadVS();
        PixelShader = compile ps_3_0 SSRGuide_PS();
    }
}

technique SSRWater
{
    pass P0
    {
        VertexShader = compile vs_3_0 FullscreenQuadVS();
        PixelShader = compile ps_3_0 SSRWater_PS();
    }
    pass Hybrid
    {
        VertexShader = compile vs_3_0 FullscreenQuadVS();
        PixelShader = compile ps_3_0 WaterCapture_PS();
    }
    pass GuideOnly
    {
        VertexShader = compile vs_3_0 FullscreenQuadVS();
        PixelShader = compile ps_3_0 WaterGuide_PS();
    }
}

technique SSRDebug
{
    pass P0
    {
        VertexShader = compile vs_3_0 FullscreenQuadVS();
        PixelShader = compile ps_3_0 SSRDebug_PS();
    }
}

technique SSRDenoise
{
    pass P0
    {
        VertexShader = compile vs_3_0 FullscreenQuadVS();
        PixelShader = compile ps_3_0 SSRDenoise_PS();
    }
}

technique SSRDenoiseUnit
{
    pass P0
    {
        VertexShader = compile vs_3_0 FullscreenQuadVS();
        PixelShader = compile ps_3_0 SSRDenoiseUnit_PS();
    }
}

technique SSRDenoiseFullUnit
{
    pass P0
    {
        VertexShader = compile vs_3_0 FullscreenQuadVS();
        PixelShader = compile ps_3_0 SSRDenoiseFullUnit_PS();
    }
}

technique SSRDenoiseFullTwo
{
    pass P0
    {
        VertexShader = compile vs_3_0 FullscreenQuadVS();
        PixelShader = compile ps_3_0 SSRDenoiseFullTwo_PS();
    }
}

technique SSRTemporal
{
    pass P0
    {
        VertexShader = compile vs_3_0 FullscreenQuadVS();
        PixelShader = compile ps_3_0 SSRTemporal_PS();
    }
}

technique SSGI
{
    pass P0
    {
        VertexShader = compile vs_3_0 FullscreenQuadVS();
        PixelShader = compile ps_3_0 SSGI_PS();
    }
}

technique GIUpsample
{
    pass P0
    {
        VertexShader = compile vs_3_0 FullscreenQuadVS();
        PixelShader = compile ps_3_0 GIUpsample_PS();
    }
}

technique ContactShadows
{
    pass P0
    {
        VertexShader = compile vs_3_0 FullscreenQuadVS();
        PixelShader = compile ps_3_0 ContactShadows_PS();
    }
}

technique ContactUpsample
{
    pass P0
    {
        VertexShader = compile vs_3_0 FullscreenQuadVS();
        PixelShader = compile ps_3_0 ContactUpsample_PS();
    }
}

technique GIContactDenoise
{
    pass P0
    {
        VertexShader = compile vs_3_0 FullscreenQuadVS();
        PixelShader = compile ps_3_0 GIContactDenoise_PS();
    }
}

technique GIContactTemporal
{
    pass P0
    {
        VertexShader = compile vs_3_0 FullscreenQuadVS();
        PixelShader = compile ps_3_0 GIContactTemporal_PS();
    }
}

technique GIContactUpsample
{
    pass P0
    {
        VertexShader = compile vs_3_0 FullscreenQuadVS();
        PixelShader = compile ps_3_0 GIContactUpsample_PS();
    }
}

technique ContactTemporal
{
    pass P0
    {
        VertexShader = compile vs_3_0 FullscreenQuadVS();
        PixelShader = compile ps_3_0 ContactTemporal_PS();
    }
}

technique SkinLight
{
    pass P0
    {
        VertexShader = compile vs_3_0 FullscreenQuadVS();
        PixelShader = compile ps_3_0 SkinLight_PS();
    }
}

technique SkinScatter
{
    pass P0
    {
        VertexShader = compile vs_3_0 FullscreenQuadVS();
        PixelShader = compile ps_3_0 SkinScatter_PS();
    }
}

technique SkinScatterFinal
{
    pass P0
    {
        VertexShader = compile vs_3_0 FullscreenQuadVS();
        PixelShader = compile ps_3_0 SkinScatterFinal_PS();
    }
}

technique SkinDebug
{
    pass P0
    {
        VertexShader = compile vs_3_0 FullscreenQuadVS();
        PixelShader = compile ps_3_0 SkinDebug_PS();
    }
}

technique SSRDebugCopy
{
    pass P0
    {
        VertexShader = compile vs_3_0 FullscreenQuadVS();
        PixelShader = compile ps_3_0 SSRDebugCopy_PS();
    }
}
