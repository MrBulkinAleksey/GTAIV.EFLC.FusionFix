#pragma once
#include <algorithm>
#include <cmath>

namespace DxrScene
{
    struct GlassBounds
    {
        float corners[8][3]{};

        // Perspective extrema lie at the vertices of the clipped box. Include
        // all twelve edge intersections when the box crosses the eye plane.
        bool Project(const float (&matrix)[4][4], float limit, float (&depth)[36][64]) const
        {
            struct Clip { float x, y, w; };
            Clip vertices[8];
            constexpr float nearPlane = 0.001f;
            float x0 = 66, y0 = 38, x1 = -2, y1 = -2, nearest = 1e20f;
            auto include = [&](Clip v) {
                const float x = 32.f * (1.f + v.x/v.w);
                const float y = 18.f * (1.f - v.y/v.w);
                if (!std::isfinite(x) || !std::isfinite(y)) return false;
                x0 = (std::min)(x0,x); x1 = (std::max)(x1,x);
                y0 = (std::min)(y0,y); y1 = (std::max)(y1,y);
                nearest = (std::min)(nearest,v.w);
                return true;
            };
            for (int i = 0; i < 8; ++i)
            {
                const auto& p = corners[i];
                auto project = [&](int row) {
                    const auto& m = matrix[row];
                    return m[0]*p[0] + m[1]*p[1] + m[2]*p[2] + m[3];
                };
                const Clip v{project(0),project(1),project(3)};
                vertices[i] = v;
                if (!std::isfinite(v.w) || (v.w >= nearPlane && !include(v))) return false;
                for (int bit = 1; bit <= 4; bit <<= 1)
                {
                    if (!(i & bit)) continue;
                    const Clip u = vertices[i ^ bit];
                    if ((v.w >= nearPlane) == (u.w >= nearPlane)) continue;
                    const float t = (nearPlane-u.w)/(v.w-u.w);
                    if (!include({u.x+t*(v.x-u.x),u.y+t*(v.y-u.y),nearPlane})) return false;
                }
            }
            if (nearest > limit || x1 < -1 || y1 < -1 || x0 > 65 || y0 > 37) return true;
            for (int y = int((std::max)(0.f,y0-1)); y <= int((std::min)(35.f,y1+1)); ++y)
                for (int x = int((std::max)(0.f,x0-1)); x <= int((std::min)(63.f,x1+1)); ++x)
                    depth[y][x] = (std::min)(depth[y][x],nearest);
            return true;
        }
    };
}
