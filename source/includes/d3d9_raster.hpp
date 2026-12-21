#pragma once

namespace GtaIV
{
    // Geometry covers integer D3D9 window coordinates. Textures and DXR
    // use pixel centres at i + 0.5. Always use the source depth dimensions
    // here, even when the pass writes a smaller target.
    struct D3D9Raster
    {
        static constexpr float Offset(float jitter) { return jitter + 0.5f; }

        static constexpr float OffsetUV(float jitter, int extent)
        {
            return extent > 0 ? Offset(jitter) / float(extent) : 0.f;
        }

        // NDC shift for projection. Subtract it when reconstructing a ray.
        float x, y;
        constexpr D3D9Raster(int width, int height)
            : x(2.f * OffsetUV(0.f, width)), y(-2.f * OffsetUV(0.f, height)) {}

        constexpr void Project(float& clipX, float& clipY, float w) const
        {
            clipX += x * w;
            clipY += y * w;
        }
    };
}
