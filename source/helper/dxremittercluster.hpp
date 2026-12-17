#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>

namespace DxrScene
{
    // One finite-area proposal for a coplanar group. Geometry, emission
    // and visibility remain exact ray queries, including holes in a sign.
    // A negative radius distinguishes a rectangular domain from a triangle.
    template<class Face, class Proposal>
    size_t EmitterCluster(const Face* faces, size_t count, float distanceSquared, Proposal& dst)
    {
        if (count < 2) return 1;
        using V = std::array<float,3>;
        auto dot = [](const auto& a, const auto& b) { return a[0]*b[0]+a[1]*b[1]+a[2]*b[2]; };
        auto cross = [](const auto& a, const auto& b) {
            return V{a[1]*b[2]-a[2]*b[1],a[2]*b[0]-a[0]*b[2],a[0]*b[1]-a[1]*b[0]};
        };
        auto unit = [&](V v) {
            const float length = std::sqrt(dot(v,v));
            if (!(length > 1e-8f)) return V{};
            for (float& component : v) component /= length;
            return v;
        };
        const auto& start = faces[0];
        const V n = unit(cross(start.u,start.v));
        // Use the shorter incident edge to avoid a quad's diagonal.
        V u{};
        std::copy_n(dot(start.u,start.u) < dot(start.v,start.v) ? start.u : start.v,3,u.begin());
        u = unit(u);
        const V v = cross(n,u);
        float x0=0, x1=0, y0=0, y1=0, area=0;
        size_t used = 1;
        for (size_t j=0; j<std::min<size_t>(count,16); ++j)
        {
            const auto& face = faces[j];
            bool planar = true;
            for (int k=0; k<3; ++k)
            {
                V p{};
                for (int a=0; a<3; ++a)
                    p[a] = (face.p[a]-start.p[a]) + (k==1 ? face.u[a] : k==2 ? face.v[a] : 0.f);
                if (std::abs(dot(n,p)) > 0.003f) { planar = false; break; }
                x0=std::min(x0,dot(p,u)); x1=std::max(x1,dot(p,u));
                y0=std::min(y0,dot(p,v)); y1=std::max(y1,dot(p,v));
            }
            if (!planar) break;
            const float w = x1-x0, h = y1-y0, box = w*h;
            const float diagonal2 = w*w+h*h;
            area += face.Area();
            if (!j || !(box > 0.f && area >= box*0.60f && area <= box*1.05f)) continue;
            // Keep individual nearby sources. Large bright panels retain
            // their separate proposals to avoid diluting local detail.
            if (diagonal2*(4.f+dst.gain) > distanceSquared) break;
            for (int a=0; a<3; ++a)
            {
                dst.p[a] = start.p[a] + u[a]*x0 + v[a]*y0;
                dst.u[a] = u[a]*w;
                dst.v[a] = v[a]*h;
            }
            dst.area = box;
            dst.radius = -0.5f*std::sqrt(diagonal2);
            used = j+1;
        }
        return used;
    }
}
