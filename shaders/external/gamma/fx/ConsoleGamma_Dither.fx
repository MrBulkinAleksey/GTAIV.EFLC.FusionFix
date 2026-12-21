float4 globalScreenSize : register(c44);
texture2D InputTex2D;

sampler2D FrameBufferSampler
{
    Texture = <InputTex2D>;

    AddressU = Clamp;
    AddressV = Clamp;
    MipFilter = Linear;
    MinFilter = Linear;
    MagFilter = Linear;
};

void VSMain(in float4 iPosition : POSITION, in float2 iTexcoord : TEXCOORD0,
            out float4 oPosition : POSITION, out float2 oTexcoord : TEXCOORD0)
{
    oPosition = iPosition;
    oTexcoord = iTexcoord;
}

#include "ConsoleTransfer.hlsli"

// Keep the final quantization noise fixed to the display. Offset the hash
// from the earlier post-processing pass so the two errors do not reinforce.
float GammaDither(float2 uv)
{
    float2 pixel = floor(globalScreenSize.xy * uv) + float2(37.0f, 113.0f);
    float3 p = frac(pixel.xyx * float3(0.1031f, 0.1030f, 0.0973f));
    p += dot(p, p.yzx + 33.33f);
    return (frac((p.x + p.y) * p.z) - 0.5f) * (1.0f / 255.0f);
}

float4 PSMain_BlitXenonGamma(float2 uv : TEXCOORD0) : COLOR0
{
    float4 color = tex2D(FrameBufferSampler, uv);

    color.rgb = Rec709Encode(SRGBDecode(color.rgb));

    color.rgb += GammaDither(uv);

    return color;
}

float4 PSMain_BlitCellGamma(float2 uv : TEXCOORD0) : COLOR0
{
    float4 color = tex2D(FrameBufferSampler, uv);

    float3 clampedColor = max(color.rgb, 0.0f);
    color.rgb = pow(clampedColor, 1.2f);

    color.rgb += GammaDither(uv);

    return color;
}

technique BlitXenonGamma
{
    pass P0
    {
        VertexShader = compile vs_3_0 VSMain();
        PixelShader = compile ps_3_0 PSMain_BlitXenonGamma();

        ZEnable = 0;
        ZWriteEnable = false;
        AlphaBlendEnable = false;
        AlphaTestEnable = false;
        StencilEnable = false;
        CullMode = None;
        ScissorTestEnable = False;
    }
}

technique BlitCellGamma
{
    pass P0
    {
        VertexShader = compile vs_3_0 VSMain();
        PixelShader = compile ps_3_0 PSMain_BlitCellGamma();

        ZEnable = 0;
        ZWriteEnable = false;
        AlphaBlendEnable = false;
        AlphaTestEnable = false;
        StencilEnable = false;
        CullMode = None;
        ScissorTestEnable = False;
    }
}