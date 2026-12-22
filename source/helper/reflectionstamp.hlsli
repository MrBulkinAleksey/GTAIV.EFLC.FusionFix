#ifndef REFLECTION_STAMP_HLSLI
#define REFLECTION_STAMP_HLSLI

// RGB of texel (0,0) identifies the frame that produced the shared
// reflection. Both outputs reserve alpha for their own depth sentinel.
// The 11/11/10 split keeps every channel exactly representable in FP16.
#ifdef __cplusplus
namespace RenderScene
{
struct ReflectionStamp { float rgb[3]; };
inline constexpr ReflectionStamp PackReflectionStamp(unsigned id)
#else
struct ReflectionStamp { float3 rgb; };
ReflectionStamp PackReflectionStamp(uint id)
#endif
{
    ReflectionStamp stamp;
    stamp.rgb[0] = float(id & 2047u);
    stamp.rgb[1] = float((id >> 11u) & 2047u);
    stamp.rgb[2] = float(id >> 22u);
    return stamp;
}
#ifdef __cplusplus
}
#endif
#endif
