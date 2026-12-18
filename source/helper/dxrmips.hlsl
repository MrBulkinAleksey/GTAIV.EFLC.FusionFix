Texture2D<float4> sourceMip : register(t0);
RWTexture2D<float4> destinationMip : register(u0);
cbuffer Reduction : register(b0) { uint srgb; }

float4 LoadLinearMip(uint2 p)
{
    float4 value = sourceMip.Load(int3(p,0));
    if (srgb) value.rgb = pow(max((value.rgb+0.055)/1.055,0.0),2.4) *
        step(0.04045,value.rgb) + value.rgb/12.92*(1.0-step(0.04045,value.rgb));
    return value;
}

[numthreads(8,8,1)]
void ReduceTexture(uint3 tid : SV_DispatchThreadID)
{
    uint2 src, dst;
    sourceMip.GetDimensions(src.x,src.y);
    destinationMip.GetDimensions(dst.x,dst.y);
    if (any(tid.xy >= dst)) return;

    // Alpha stores fractional coverage for the stochastic cutout test.
    float4 result = 0.0;
    [branch] if (all(src == 2u*dst))
    {
        uint2 p = tid.xy*2u;
        result = (LoadLinearMip(p) + LoadLinearMip(p+uint2(1,0)) +
                  LoadLinearMip(p+uint2(0,1)) + LoadLinearMip(p+1u))*0.25;
    }
    else
    {
        // Integrate the complete footprint, including odd edges and 1xN chains.
        float2 scale = float2(src)/float2(dst);
        float2 lo = float2(tid.xy)*scale;
        float2 hi = float2(tid.xy+1u)*scale;
        [loop] for (uint y=uint(lo.y);y<min(src.y,uint(ceil(hi.y)));++y)
        [loop] for (uint x=uint(lo.x);x<min(src.x,uint(ceil(hi.x)));++x)
        {
            float2 p = float2(x,y);
            float2 w = min(p+1.0,hi)-max(p,lo);
            result += LoadLinearMip(uint2(x,y))*w.x*w.y;
        }
        result /= scale.x*scale.y;
    }
    if (srgb) result.rgb = lerp(result.rgb*12.92,1.055*pow(max(0.0,result.rgb),1.0/2.4)-0.055,
        step(0.0031308,result.rgb));
    destinationMip[tid.xy] = result;
}
