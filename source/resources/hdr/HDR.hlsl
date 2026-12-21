// HDR output
//
// The back buffer is 16-bit float. Everything is composited into it exactly like in SDR: the game's
// post processing writes gamma encoded color, which is no longer clipped at 1.0, and the interface is
// drawn on top of it. This pass runs last and turns that into scRGB for the display: 1.0 in gamma space
// becomes paper white, highlights above it roll off towards the peak brightness of the display.

#include "../../../shaders/external/gamma/fx/ConsoleTransfer.hlsli"

sampler2D Composite : register(s0);

float4 gOutput : register(c0); // x: paper white / 80 nits, y: peak / paper white, z: roll-off start in paper whites, w: console gamma mode

float4 PS_HDROutput(float2 uv : TEXCOORD0) : COLOR0
{
    float3 color = max(tex2Dlod(Composite, float4(uv, 0.0, 0.0)).rgb, 0.0);

    // Convert directly to scRGB. FP16 output needs no 8-bit gamma dither.
    // Cell's 1.2 power combines with the display decode into one power.
    [branch] if (gOutput.w == 1.0)
        color = Rec709Encode(SRGBDecode(color));
    float3 linearColor = pow(max(color, 0.0), gOutput.w == 2.0 ? 2.64 : 2.2);

    float peak = gOutput.y;
    float start = gOutput.z;
    float brightest = max(linearColor.r, max(linearColor.g, linearColor.b));
    if (brightest > start)
    {
        float range = max(peak - start, 0.0001);
        float mapped = start + range * (1.0 - exp(-(brightest - start) / range));
        linearColor *= mapped / brightest;
    }

    return float4(linearColor * gOutput.x, 1.0);
}
