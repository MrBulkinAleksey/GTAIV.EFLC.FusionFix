SamplerState linearClamp : register(s0);
Texture2D<float4> sourceMip : register(t0);
RWTexture2D<float4> destinationMip : register(u0);
cbuffer Reduction : register(b0) { uint srgb; }

[numthreads(8,8,1)]
void ReduceTexture(uint3 tid : SV_DispatchThreadID)
{
    uint2 src, dst;
    sourceMip.GetDimensions(src.x,src.y);
    destinationMip.GetDimensions(dst.x,dst.y);
    if (any(tid.xy >= dst)) return;

    // A regular reduction samples exactly between parent texels. The SRV
    // decodes sRGB before filtering and keeps fractional coverage linear.
    float4 result;
    [branch] if (all(src <= 2u*dst))
    {
        result = sourceMip.SampleLevel(linearClamp,(float2(tid.xy)+0.5)/float2(dst),0);
    }
    else
    {
        // Odd dimensions need the full area integral. Use integer boundaries
        // in units of 1/dst so no rounded edge includes an extra texel.
        uint2 lo = tid.xy*src;
        uint2 hi = lo+src;
        // For 2n+1 -> n the footprint always spans [2i,2i+3).
        // Even axes span two texels, and a collapsed axis spans one.
        uint2 first = 2u*tid.xy;
        uint2 end = first + (src - 2u*(dst-1u));
        result = 0.0;
        [loop] for (uint y=first.y;y<end.y;++y)
        [loop] for (uint x=first.x;x<end.x;++x)
        {
            uint2 p = uint2(x,y)*dst;
            uint2 w = min(p+dst,hi)-max(p,lo);
            result += sourceMip.Load(int3(x,y,0))*float(w.x*w.y);
        }
        result /= float(src.x*src.y);
    }
    if (srgb) result.rgb = lerp(result.rgb*12.92,1.055*pow(max(0.0,result.rgb),1.0/2.4)-0.055,
        step(0.0031308,result.rgb));
    destinationMip[tid.xy] = result;
}
