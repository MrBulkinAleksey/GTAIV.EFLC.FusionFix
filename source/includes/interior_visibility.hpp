#pragma once

#include <array>
#include <cmath>
#include <cstdint>
#include <span>

namespace GtaIV::InteriorVisibility
{
    // CE runtime portal corners have a 16-byte stride.
    struct Point
    {
        float x, y, z, pad = 0.f;
        Point operator-(Point p) const { return {x-p.x,y-p.y,z-p.z}; }
    };
    using Quad = std::array<Point,4>;
    static_assert(sizeof(Quad) == 64);

    struct Portal
    {
        int32_t a, b;
        Quad corners;
        bool Touches(int room) const { return a == room || b == room; }
    };

    inline float Dot(Point a, Point b) { return a.x*b.x + a.y*b.y + a.z*b.z; }

    inline Point Cross(Point a, Point b)
    {
        return {a.y*b.z-a.z*b.y, a.z*b.x-a.x*b.z, a.x*b.y-a.y*b.x};
    }

    inline bool Valid(const Quad& q)
    {
        const Point n = Cross(q[1]-q[0],q[2]-q[0]);
        const float area2 = Dot(n,n);
        if (!std::isfinite(area2) || area2 < 1.e-8f ||
            std::abs(Dot(n,q[3]-q[0])) > 0.01f*std::sqrt(area2)) return false;
        for (unsigned i = 1; i < 4; ++i)
        {
            const Point edge = Cross(q[(i+1)%4]-q[i],q[(i+2)%4]-q[i]);
            const float winding = Dot(n,edge);
            if (!std::isfinite(winding) || winding <= 0.f) return false;
        }
        return true;
    }

    // Only reject a sightline if the entire exit lies outside a plane
    // through the eye and an edge of the first door. Keep a 5 cm margin
    // on either side. An edge-on door or uncertain projection stays open.
    inline bool Separated(Point eye, const Quad& door, const Quad& exit)
    {
        for (unsigned i = 0; i < 4; ++i)
        {
            const Point a = door[i]-eye, b = door[(i+1)%4]-eye;
            const Point n = Cross(a,b);
            const float margin = 0.05f*std::sqrt(Dot(n,n));
            const float side = Dot(n,door[(i+2)%4]-eye);
            const float other = Dot(n,door[(i+3)%4]-eye);
            const bool positive = side > margin && other > margin;
            const bool negative = side < -margin && other < -margin;
            if (!positive && !negative) continue;
            bool outside = true;
            for (const auto& p : exit)
            {
                const float d = Dot(n,p-eye);
                outside &= positive ? d < -margin : d > margin;
            }
            if (outside) return true;
        }
        return false;
    }

    struct Plane { Point normal; float offset; };

    // An indirect route to the street must cross both openings. Only drop
    // it when one padded view plane excludes both entire quads. Retain the
    // city for visible doors, direct exits and near edges.
    inline bool Outside(const Quad& door, const Quad& exit, std::span<const Plane> view, float margin)
    {
        for (const auto& plane : view)
        {
            const float length2 = Dot(plane.normal,plane.normal);
            if (!(length2 > 0.f) || !std::isfinite(length2) || !std::isfinite(plane.offset)) continue;
            const float edge = -margin*std::sqrt(length2);
            bool outside = true;
            for (const auto& q : {&door,&exit})
                for (Point p : *q)
                    outside &= Dot(p,plane.normal)+plane.offset < edge;
            if (outside) return true;
        }
        return false;
    }

    // Room zero is the exterior connection. Test all exterior portals,
    // including ones in other rooms, without assuming that doors are shut.
    inline bool Enclosed(Point eye, int room, int rooms, std::span<const Portal> portals,
        std::span<const Plane> view = {}, bool previouslyEnclosed = false)
    {
        if (room <= 0 || room >= rooms || rooms > 63 || portals.empty()) return false;
        if (!std::isfinite(Dot(eye,eye))) return false;
        bool found = false, exterior = false;
        for (const auto& p : portals)
        {
            if (p.a < 0 || p.b < 0 || p.a >= rooms || p.b >= rooms || p.a == p.b) return false;
            if (!Valid(p.corners)) return false;
            exterior |= p.Touches(0);
            if (p.Touches(room))
            {
                if (p.Touches(0)) return false;
                found = true;
            }
        }
        if (!found || !exterior) return false;
        for (const auto& door : portals)
            if (door.Touches(room))
                for (const auto& exit : portals)
                    if (exit.Touches(0) && !Separated(eye,door.corners,exit.corners) &&
                        !Outside(door.corners,exit.corners,view,previouslyEnclosed ? 0.25f : 0.65f)) return false;
        return true;
    }
}
