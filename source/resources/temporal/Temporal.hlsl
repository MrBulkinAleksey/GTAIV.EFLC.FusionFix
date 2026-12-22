#include "../../helper/rasterhistory.hlsli"

// Temporal anti-aliasing shaders: object motion vectors, camera motion vectors and the resolve.
//
// Motion vectors are stored as (previous - current) in texture coordinates, jitter excluded:
// the history of a pixel is fetched at uv + motion.

// ---------------------------------------------------------------------------------------------
// Object motion vectors
//
// Moving entities are drawn a second time after the G-buffer pass, with the vertex buffers and
// bones they were drawn with, into the motion vector target. The clip position is computed
// exactly as the game shaders do it, so the logarithmic depth written here matches the depth
// buffer and the depth test keeps only the visible surface of the object.

row_major float4x4 gWorld         : register(c0);
row_major float4x4 gPrevWorld     : register(c4);
row_major float4x4 gWorldViewProj : register(c8);
row_major float4x4 gViewProj      : register(c12); // current, without jitter
row_major float4x4 gPrevViewProj  : register(c16); // previous, without jitter
float4 gBoneParams                : register(c20); // x: bone row v, y: 1 / bone texture width, z: previous bones present
float4 gBoneMtx[144]              : register(c64);

sampler2D PrevBoneTex : register(s0); // vertex texture: 3 texels per bone, one row per pose

struct VelocityOut
{
    float4 Position : POSITION;
    float3 Current  : TEXCOORD0;
    float3 Previous : TEXCOORD1;
    float  ClipW    : TEXCOORD2;
};

float4 GameClipPosition(float3 p)
{
    // Same instruction order as the game shaders: mul c9, mad c8, mad c10, add c11
    float4 clip = p.y * gWorldViewProj[1];
    clip = p.x * gWorldViewProj[0] + clip;
    clip = p.z * gWorldViewProj[2] + clip;
    return clip + gWorldViewProj[3];
}

VelocityOut MakeVelocityOut(float3 current, float3 previous)
{
    VelocityOut o;
    o.Position = GameClipPosition(current);
    o.ClipW = o.Position.w;

    float4 currentWorld = mul(float4(current, 1.0), gWorld);
    float4 previousWorld = mul(float4(previous, 1.0), gPrevWorld);
    o.Current = mul(float4(currentWorld.xyz, 1.0), gViewProj).xyw;
    o.Previous = mul(float4(previousWorld.xyz, 1.0), gPrevViewProj).xyw;
    return o;
}

VelocityOut VS_VelocityRigid(float4 position : POSITION)
{
    return MakeVelocityOut(position.xyz, position.xyz);
}

// gta_vehicle_tire draws a rigid wheel through its own transform before
// applying WVP. VS3 can also flatten the contact patch. Reconstruct both
// endpoints with the state captured for each draw, including suspension.
float4 gWheelCurrent[11]  : register(c21);
float4 gWheelPrevious[11] : register(c32);

float3 WheelPosition(float3 p, float4 pose[11])
{
    float3 q = p.y * pose[1].xyz;
    q = p.x * pose[0].xyz + q;
    q = p.z * pose[2].xyz + q;
    return q + pose[3].xyz;
}

float4 WheelClip(float3 p, float4 pose[11])
{
    float3 q = WheelPosition(p, pose);
    [branch] if (pose[10].z > 0.0)
    {
        float4 shape = pose[4];
        float4 tire = pose[5];
        float radiusSq = dot(p.yz, p.yz);
        if (radiusSq > tire.x * tire.x)
        {
            float3 scaled = p * tire.w;
            float outer = tire.x * 1.1;
            float contact = tire.y + 0.03 - q.z;
            if (radiusSq * tire.w > outer * outer && contact > 0.0)
            {
                scaled.x += (shape.x * p.x - shape.w) * min(1.0, contact * tire.z);
                scaled.yz += shape.yz * max(0.0, tire.y - q.z);
            }
            q = WheelPosition(scaled, pose);
        }
    }
    float4 clip = q.y * pose[7];
    clip = q.x * pose[6] + clip;
    clip = q.z * pose[8] + clip;
    return clip + pose[9];
}

VelocityOut VS_VelocityWheel(float4 position : POSITION)
{
    VelocityOut o;
    o.Position = WheelClip(position.xyz, gWheelCurrent);
    o.ClipW = o.Position.w;
    float4 previous = WheelClip(position.xyz, gWheelPrevious);
    // View space looks down -Z. Removing the projection offset adds
    // jitter times clip W. Keep the actual raster position for depth.
    o.Current = float3(o.Position.xy + gWheelCurrent[10].xy * o.Position.w, o.Position.w);
    o.Previous = float3(previous.xy + gWheelPrevious[10].xy * previous.w, previous.w);
    return o;
}

float4 PrevBone(float index, float row)
{
    float u = (index + row + 0.5) * gBoneParams.y;
    return tex2Dlod(PrevBoneTex, float4(u, gBoneParams.x, 0.0, 0.0));
}

// Vehicle parts such as gta_vehicle_tire and gta_vehicle_rims1 VS2/VS4
// select one matrix per vertex. Their declarations can omit BLENDWEIGHT.
VelocityOut VS_VelocitySingleBone(float4 position : POSITION, float4 indices : BLENDINDICES)
{
    float index = indices.x * 765.005859;
    float4 p = float4(position.xyz, 1.0);
    float3 current = float3(dot(p, gBoneMtx[index]), dot(p, gBoneMtx[index + 1]), dot(p, gBoneMtx[index + 2]));
    float3 previous = current;
    if (gBoneParams.z > 0.0)
    {
        previous = float3(dot(p, PrevBone(index, 0.0)), dot(p, PrevBone(index, 1.0)), dot(p, PrevBone(index, 2.0)));
    }
    return MakeVelocityOut(current, previous);
}

float3 SkinPosition(float4 p, float4 weights, float4 idx)
{
    // Blend order matches the game shaders: y, x, z, w
    float4 r1 = weights.y * gBoneMtx[idx.y];
    float4 r2 = weights.y * gBoneMtx[idx.y + 1];
    float4 r3 = weights.y * gBoneMtx[idx.y + 2];
    r1 = gBoneMtx[idx.x] * weights.x + r1;
    r2 = gBoneMtx[idx.x + 1] * weights.x + r2;
    r3 = gBoneMtx[idx.x + 2] * weights.x + r3;
    r1 = gBoneMtx[idx.z] * weights.z + r1;
    r2 = gBoneMtx[idx.z + 1] * weights.z + r2;
    r3 = gBoneMtx[idx.z + 2] * weights.z + r3;
    r1 = gBoneMtx[idx.w] * weights.w + r1;
    r2 = gBoneMtx[idx.w + 1] * weights.w + r2;
    r3 = gBoneMtx[idx.w + 2] * weights.w + r3;

    return float3(dot(p, r1), dot(p, r2), dot(p, r3));
}

VelocityOut VS_VelocitySkinned(float4 position : POSITION, float4 weights : BLENDWEIGHT, float4 indices : BLENDINDICES)
{
    float4 idx = indices * 765.005859;
    float4 p = float4(position.xyz, 1.0);
    float3 current = SkinPosition(p, weights, idx);
    float3 previous = current;

    if (gBoneParams.z > 0.0)
    {
        float4 q1 = weights.x * PrevBone(idx.x, 0.0) + weights.y * PrevBone(idx.y, 0.0) + weights.z * PrevBone(idx.z, 0.0) + weights.w * PrevBone(idx.w, 0.0);
        float4 q2 = weights.x * PrevBone(idx.x, 1.0) + weights.y * PrevBone(idx.y, 1.0) + weights.z * PrevBone(idx.z, 1.0) + weights.w * PrevBone(idx.w, 1.0);
        float4 q3 = weights.x * PrevBone(idx.x, 2.0) + weights.y * PrevBone(idx.y, 2.0) + weights.z * PrevBone(idx.z, 2.0) + weights.w * PrevBone(idx.w, 2.0);
        previous = float3(dot(p, q1), dot(p, q2), dot(p, q3));
    }

    return MakeVelocityOut(current, previous);
}

float4 gDepthParams : register(c0); // x: 1 / near, y: 1 / log2(far / near), z: depth bias

// A point on or behind the previous eye plane has no history. Move it
// off screen even if dividing by negative w would mirror it into the frame.
// One viewport is enough to reject history and fits in the half-float target.
float2 MotionUV(float2 current, float3 previous, float minimumW = 1e-5)
{
    float2 delta = previous.xy / max(previous.z, minimumW) - current;
    return previous.z > minimumW ? clamp(delta * float2(0.5, -0.5), -1.0, 1.0) : float2(1.0, 1.0);
}

float4 PS_Velocity(VelocityOut i, out float depth : DEPTH) : COLOR0
{
    depth = log2(max(i.ClipW * gDepthParams.x, 1e-5)) * gDepthParams.y - gDepthParams.z;
    float2 current = i.Current.xy / max(i.Current.z, 1e-5);
    return float4(MotionUV(current, i.Previous), 0.0, 1.0);
}

// ---------------------------------------------------------------------------------------------
// Camera motion vectors, reprojected from the depth buffer, and in the same pass the depth for the resolve, DLSS
// and FSR: the standard [0, 1] depth of a perspective projection, from the logarithmic one, taken like the motion
// vectors before transparent geometry is drawn

sampler2D SceneDepth : register(s0);

float4 gMotionNdc : register(c0); // UV to unjittered NDC, including the D3D9 raster offset
float4 gDepthRange : register(c1); // far / (far - near), stationary camera, log2(far / near), minimum W / near
row_major float4x4 gReproject : register(c2); // (NDC, 1, near / viewDepth) to previous clip divided by viewDepth

struct CameraMotionOut
{
    float4 Motion : COLOR0;
    float4 Depth  : COLOR1;
#ifdef WRITE_SCENE_DEPTH
    float4 SceneLogDepth : COLOR2;
#endif
};

CameraMotionOut PS_CameraMotion(float2 uv : TEXCOORD0)
{
    float z = tex2Dlod(SceneDepth, float4(uv, 0.0, 0.0)).r;
    // Clear depth represents a direction. The sky follows rotation and
    // lens changes without parallax from the camera's translation.
    float ratio = z >= 1.0 ? 0.0 : exp2(-z * gDepthRange.z);

    // Avoid round-off in a stationary reprojection. Objects and grass
    // still overwrite their own pixels in the subsequent motion passes.
    CameraMotionOut o;
    o.Motion = float4(0.0, 0.0, 0.0, 1.0);
    [branch] if (gDepthRange.y == 0.0)
    {
        float2 ndc = uv * gMotionNdc.xy + gMotionNdc.zw;
        float4 previous = mul(float4(ndc, 1.0, ratio), gReproject);
        o.Motion.xy = MotionUV(ndc, previous.xyw, max(1e-8, ratio * gDepthRange.w));
    }
#ifdef WRITE_SCENE_DEPTH
    o.SceneLogDepth = z;
#endif
    o.Depth = saturate(gDepthRange.x * (1.0 - ratio));
    return o;
}

// ---------------------------------------------------------------------------------------------
// Reactive mask: particles, glass and other transparent geometry have no motion vectors of their own.
// Their pixels are found by comparing the final scene with a copy taken right after the fog pass, before
// transparent geometry and visual effects are drawn, and follow the current frame more.

sampler2D SceneTex  : register(s0);
sampler2D OpaqueTex : register(s1); // luminance of the scene before transparent geometry

float4 gReactive : register(c0); // x: scale, y: maximum

float Luma(float3 c)
{
    return dot(c, float3(0.2126, 0.7152, 0.0722));
}

float SceneLuma(float2 uv)
{
    // Keep an overflowing HDR highlight out of the half-float mask and
    // the x / (1 + x) comparison below.
    return Luma(clamp(tex2Dlod(SceneTex, float4(uv, 0.0, 0.0)).rgb, 0.0, 65000.0));
}

float4 PS_OpaqueLuma(float2 uv : TEXCOORD0) : COLOR0
{
    return SceneLuma(uv).xxxx;
}

float ReactiveValue(float scene, float opaque, float4 params)
{
    // Compared after a tonemap, a bright particle on a dark background counts as much as a dark one on a
    // bright background
    scene = max(scene, 0.0);
    opaque = max(opaque, 0.0);
    float difference = abs(scene / (1.0 + scene) - opaque / (1.0 + opaque));
    return saturate(difference * params.x) * params.y;
}

float4 PS_Reactive(float2 uv : TEXCOORD0) : COLOR0
{
    float scene = SceneLuma(uv);
    float opaque = tex2Dlod(OpaqueTex, float4(uv, 0.0, 0.0)).r;
    return ReactiveValue(scene, opaque, gReactive).xxxx;
}

// ---------------------------------------------------------------------------------------------
// Resolve

sampler2D CurrentTex  : register(s0);
sampler2D HistoryTex  : register(s1);
sampler2D MotionTex   : register(s2);
sampler2D DepthTex    : register(s3); // standard [0, 1] depth, before transparent geometry
sampler2D OpaqueLumaTex : register(s4); // see the reactive mask

float4 gTexel   : register(c0); // 1 / width, 1 / height, width, height
float4 gTaa     : register(c1); // z: history valid, w: variance clip gamma
float4 gBlend   : register(c2); // x: minimum current weight, y: maximum current weight, z: weight per pixel of motion, w: luma weight
float4 gResolveReactive : register(c3); // x: scale, y: maximum current weight, z: enabled
float4 gKernel[3] : register(c4); // normalized 3x3 reconstruction weights for this jitter

// Luminance weighted reversible tonemap: keeps bright samples from dominating the filters
float3 Compress(float3 c)
{
    return c / (1.0 + Luma(c) * gBlend.w);
}

float3 Expand(float3 c)
{
    return c / max(1.0 - Luma(c) * gBlend.w, 1.0 / 65504.0);
}

float3 ToYCoCg(float3 c)
{
    return float3(dot(c, float3(0.25, 0.5, 0.25)), dot(c, float3(0.5, 0.0, -0.5)), dot(c, float3(-0.25, 0.5, -0.25)));
}

float3 FromYCoCg(float3 c)
{
    return float3(c.x + c.y - c.z, c.x + c.z, c.x - c.y - c.z);
}

float3 FetchHistory(float2 historyUV, float2 motionPx)
{
    // ScreenQuad starts at texel centres and local TAA runs at native
    // resolution. Take the fraction before adding the large pixel index.
    float2 f = frac(motionPx);
    float2 tail = 0.5 * f * (1.0 - f);
    float2 w12 = 1.0 + tail;
    // The central bilinear offset relative to historyUV is w2/w12 - f.
    float2 tc12 = historyUV + (tail * (2.0 * f - 1.0) / w12) * gTexel.xy;
    float3 result = tex2Dlod(HistoryTex, float4(tc12, 0.0, 0.0)).rgb;

    // At whole-pixel displacements the four outer Catmull-Rom weights
    // vanish. This includes all stationary background pixels.
    [branch] if (any(f != 0.0))
    {
        float2 w3 = -tail * f;
        float2 w0 = -tail - w3;
        float2 tc0 = historyUV - (1.0 + f) * gTexel.xy;
        float2 tc3 = historyUV + (2.0 - f) * gTexel.xy;
        result *= w12.x * w12.y;
        result += tex2Dlod(HistoryTex, float4(tc12.x, tc0.y, 0.0, 0.0)).rgb * (w12.x * w0.y);
        result += tex2Dlod(HistoryTex, float4(tc0.x, tc12.y, 0.0, 0.0)).rgb * (w0.x * w12.y);
        result += tex2Dlod(HistoryTex, float4(tc3.x, tc12.y, 0.0, 0.0)).rgb * (w3.x * w12.y);
        result += tex2Dlod(HistoryTex, float4(tc12.x, tc3.y, 0.0, 0.0)).rgb * (w12.x * w3.y);
        // The five-tap cross omits four corners with this combined weight.
        result /= 1.0 - tail.x * tail.y;
    }
    return ToYCoCg(Compress(clamp(result, 0.0, 65000.0)));
}

float3 ClipTowardsCenter(float3 boxMin, float3 boxMax, float3 history)
{
    float3 center = 0.5 * (boxMax + boxMin);
    float3 extents = 0.5 * (boxMax - boxMin) + 0.00001;
    float3 offset = history - center;
    float3 units = abs(offset / extents);
    float maxUnit = max(units.x, max(units.y, units.z));
    return center + offset / max(1.0, maxUnit);
}

struct ResolveOut
{
    float4 Color   : COLOR0;
#ifndef RESOLVE_IN_PLACE
    float4 History : COLOR1;
#endif
};

// Reject a newly visible receiver before looking for a nearer donor.
// The local resolve can then skip its entire depth neighbourhood.
bool HistoryReceiver(sampler2D vectors, float2 uv, out float2 motion)
{
    motion = tex2Dlod(vectors, float4(uv, 0.0, 0.0)).xy;
    float2 own = uv + motion;
    return InsideRaster(own.x, own.y, 1.0, 1.0);
}

// The receiver is visible. Check both ends of a borrowed vector too.
float2 HistoryMotion(sampler2D vectors, float2 uv, float2 texel, float2 offset, float2 motion)
{
    [branch]
    if (any(offset != 0.0))
    {
        // HistoryDonor only returns offsets inside the active image.
        float2 donor = uv + offset * texel;
        float2 candidate = tex2Dlod(vectors, float4(donor, 0.0, 0.0)).xy;
        float2 source = donor + candidate;
        float2 target = uv + candidate;
        if (InsideRaster(source.x, source.y, 1.0, 1.0) && InsideRaster(target.x, target.y, 1.0, 1.0))
            motion = candidate;
    }
    return motion;
}

// Share the eight depth taps between donor selection and the thin
// silhouette test. Steady depth also needs the full range for clamping.
float2 HistoryDonor(sampler2D depths, float2 uv, float2 texel, float centre,
                    float edge, bool logarithmic, out ForegroundDepths layers, out float farthest)
{
    layers.closest = layers.second = farthest = centre;
    float2 nearest = 0.0;
    float votes = 0.0;
    [unroll]
    for (int i = 0; i < 8; ++i)
    {
        int2 offset = ForegroundOffsets[i];
        float2 tap = uv + offset * texel;
        float d = tex2Dlod(depths, float4(tap, 0.0, 0.0)).r;
        bool inside = HistoryNeighbourAxis(uv.x, texel.x, offset.x) &&
                      HistoryNeighbourAxis(uv.y, texel.y, offset.y);
        votes += HistoryDepthVote(inside, d, centre + edge);
        // A clamped tap cannot confirm its own motion. Logarithmic depth
        // needs the full range, including zero, for the depth clamp.
        if (!logarithmic) d = InputDonorDepth(d, centre);
        if (!inside) d = centre;
        if (d < layers.closest) nearest = offset;
        layers = AddForegroundDepth(layers, d);
        farthest = max(farthest, d);
    }
    bool supported = logarithmic ? SteadyForegroundSupported(layers, centre, edge)
                                 : ForegroundSupported(layers, centre);
    return supported && votes <= 0.0 ? nearest : float2(0.0, 0.0);
}

ResolveOut PS_TemporalResolve(float2 uv : TEXCOORD0)
{
    static const float2 offsets[9] =
    {
        float2(-1.0, -1.0), float2(0.0, -1.0), float2(1.0, -1.0),
        float2(-1.0,  0.0), float2(0.0,  0.0), float2(1.0,  0.0),
        float2(-1.0,  1.0), float2(0.0,  1.0), float2(1.0,  1.0)
    };

    float3 m1 = 0.0;
    float3 m2 = 0.0;
    float3 boxMin = 65504.0;
    float3 boxMax = -65504.0;
    float3 filtered = 0.0;
    float centreLuma = 0.0;

    [unroll]
    for (int i = 0; i < 9; ++i)
    {
        float2 tap = uv + offsets[i] * gTexel.xy;
        float3 sampleColor = clamp(tex2Dlod(CurrentTex, float4(tap, 0.0, 0.0)).rgb, 0.0, 65000.0);
        if (i == 4) centreLuma = Luma(sampleColor);
        float3 c = ToYCoCg(Compress(sampleColor));

        m1 += c;
        m2 += c * c;
        boxMin = min(boxMin, c);
        boxMax = max(boxMax, c);

        filtered += c * gKernel[i / 3][i % 3];
    }

    // A uniform neighbourhood clips every history sample back to
    // current. Avoid reprojection, five history taps and the reactive read.
    float3 result = filtered;
    [branch]
    if (gTaa.z > 0.0 && any(boxMin != boxMax))
    {
        float2 receiver;
        [branch]
        if (HistoryReceiver(MotionTex, uv, receiver))
        {
            float centreDepth = tex2Dlod(DepthTex, float4(uv, 0.0, 0.0)).r;
            ForegroundDepths layers;
            float farthest;
            float2 closestOffset = HistoryDonor(DepthTex, uv, gTexel.xy, centreDepth,
                                                InputDepthTolerance(centreDepth), false, layers, farthest);

            float2 motion = HistoryMotion(MotionTex, uv, gTexel.xy, closestOffset, receiver);
            float2 historyUV = uv + motion;
            float3 mean = m1 / 9.0;
            float3 sigma = sqrt(max(m2 / 9.0 - mean * mean, 0.0));
            float3 clipMin = max(boxMin, mean - gTaa.w * sigma);
            float3 clipMax = min(boxMax, mean + gTaa.w * sigma);
            float2 motionPx = motion * gTexel.zw;
            float3 history = ClipTowardsCenter(clipMin, clipMax, FetchHistory(historyUV, motionPx));

            float speed = length(motionPx);
            float currentWeight = lerp(gBlend.x, gBlend.y, saturate(speed * gBlend.z));

            [branch]
            if (gResolveReactive.z > 0.0)
            {
                float opaque = tex2Dlod(OpaqueLumaTex, float4(uv, 0.0, 0.0)).r;
                currentWeight = max(currentWeight, ReactiveValue(centreLuma, opaque, gResolveReactive));
            }

            result = lerp(history, filtered, currentWeight);
        }
    }

    ResolveOut o;
    // Independent channel clipping in YCoCg can move the result outside
    // the original RGB range. Keep the next frame's FP16 history finite.
    o.Color = float4(clamp(Expand(FromYCoCg(result)), 0.0, 65504.0), 1.0);
#ifndef RESOLVE_IN_PLACE
    o.History = o.Color;
#endif
    return o;
}

// ---------------------------------------------------------------------------------------------
// Rain after the resolve: the rain has no motion vectors, so it's drawn into a copy of the scene and what it
// changed there is added to the picture once the resolve, DLAA or FSR made it. Added rather than blended, the
// layer works for any blend mode the rain draws with.

sampler2D RainTex      : register(s0); // the copy of the scene with the rain
sampler2D RainSceneTex : register(s1); // the scene without it

float4 PS_RainLayer(float2 uv : TEXCOORD0) : COLOR0
{
    // Clamped first: an infinite pixel of the scene would leave infinity minus infinity
    float3 rain = clamp(tex2Dlod(RainTex, float4(uv, 0.0, 0.0)).rgb, -65504.0, 65504.0);
    float3 scene = clamp(tex2Dlod(RainSceneTex, float4(uv, 0.0, 0.0)).rgb, -65504.0, 65504.0);
    return float4(clamp(rain - scene, -65504.0, 65504.0), 0.0);
}

sampler2D RainLayerTex : register(s0);

float4 gRainOffset : register(c0); // xy: where the jitter moved the layer, in its texture coordinates

float4 PS_RainComposite(float2 uv : TEXCOORD0) : COLOR0
{
    return float4(tex2Dlod(RainLayerTex, float4(uv + gRainOffset.xy, 0.0, 0.0)).rgb, 0.0);
}

// ---------------------------------------------------------------------------------------------
// Steady depth: the logarithmic depth averaged over the jitter, for what reads depth after the resolve or
// samples it at a few points (depth of field, sun shafts, the coronas' occlusion). On edges the jittered depth
// flips between the near and the far surface from frame to frame; there the reprojected history, clamped to the
// neighbourhood, takes most of the weight.

sampler2D SteadyNowTex    : register(s0); // _DEFERRED_GBUFFER_3_, logarithmic depth
sampler2D SteadyHistTex   : register(s1);
sampler2D SteadyMotionTex : register(s2);

float4 gSteadyTexel  : register(c0); // 1 / width, 1 / height, width, height
float4 gSteadyBlend  : register(c1); // x: minimum current weight, y: maximum, z: weight per pixel of motion, w: history valid
float4 gSteadyEdge   : register(c2); // x: edge threshold, yz: previous to current log depth scale and bias

float4 PS_SteadyDepth(float2 uv : TEXCOORD0) : COLOR0
{
    float now = tex2Dlod(SteadyNowTex, float4(uv, 0.0, 0.0)).r;
    [branch] if (gSteadyBlend.w <= 0.0)
        return float4(now, 0.0, 0.0, 1.0);

    ForegroundDepths layers;
    float farthest;
    float2 nearestOffset = HistoryDonor(SteadyNowTex, uv, gSteadyTexel.xy, now,
                                        gSteadyEdge.x, true, layers, farthest);

    // Flat surfaces barely move with the jitter
    [branch]
    if (farthest - layers.closest <= gSteadyEdge.x)
        return float4(now, 0.0, 0.0, 1.0);

    float2 receiver;
    [branch] if (!HistoryReceiver(SteadyMotionTex, uv, receiver))
        return float4(now, 0.0, 0.0, 1.0);

    float2 motion = HistoryMotion(SteadyMotionTex, uv, gSteadyTexel.xy, nearestOffset, receiver);
    float2 historyUV = uv + motion;
    float previous = tex2Dlod(SteadyHistTex, float4(historyUV, 0.0, 0.0)).r;
    // Clear depth represents sky even when the far plane moves out.
    float converted = previous >= 1.0 ? 1.0 : previous * gSteadyEdge.y + gSteadyEdge.z;
    float history = clamp(converted, layers.closest, farthest);
    float speed = length(motion * gSteadyTexel.zw);
    float weight = lerp(gSteadyBlend.x, gSteadyBlend.y, saturate(speed * gSteadyBlend.z));
    return float4(lerp(history, now, weight), 0.0, 0.0, 1.0);
}

// ---------------------------------------------------------------------------------------------
// Player mesh silhouette shadow map (linear view-space depth from local/filler lights)
// The fourth column of the light ViewProj gives the linear depth used by deferred lighting.

struct PlayerShadowOut
{
    float4 Position : POSITION;
    float  Depth    : TEXCOORD0;
};

PlayerShadowOut MakePlayerShadowOut(float3 localPos)
{
    PlayerShadowOut o;
    float4 worldPos = mul(float4(localPos, 1.0), gWorld);
    o.Position = mul(float4(worldPos.xyz, 1.0), gWorldViewProj);
    o.Depth = o.Position.w;
    return o;
}

PlayerShadowOut VS_PlayerShadowRigid(float4 position : POSITION)
{
    return MakePlayerShadowOut(position.xyz);
}

PlayerShadowOut VS_PlayerShadowSkinned(float4 position : POSITION, float4 weights : BLENDWEIGHT, float4 indices : BLENDINDICES)
{
    float3 skinned = SkinPosition(float4(position.xyz, 1.0), weights, indices * 765.005859);
    return MakePlayerShadowOut(skinned);
}

float4 PS_PlayerShadow(PlayerShadowOut i) : COLOR0
{
    return float4(i.Depth, 0.0, 0.0, 1.0);
}
