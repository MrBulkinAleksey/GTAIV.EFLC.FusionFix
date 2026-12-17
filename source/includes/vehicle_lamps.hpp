#pragma once

#include "raytracing_scene_protocol.hpp"
#include <cmath>
#include <span>

namespace RayTracingSceneProtocol
{
    struct VehicleLamps
    {
        struct Point { float x, y, z; };
        uint32_t ownerKey = 0;
        uint32_t valid = 0;
        Point positions[8]{}; // front pair, rear pair, four indicators
    };

    constexpr bool RearLampPair(const Light& light, uint32_t channel)
    {
        // VehicleBeamHistoryKey preserves the exact submission when the
        // shadow adapter is active. Stock CE uses the same key for both
        // paths, with a wide (~89 degree) or single (~54 degree) cone.
        return channel == 6u || (channel < 2u && IsBrakeProjection(light) && light.OuterCos < 0.4f);
    }

    inline void BindVehicleLamps(Light& light, std::span<const VehicleLamps> vehicles)
    {
        namespace F = LightFlags;
        using Point = VehicleLamps::Point;
        if (!(light.Flags & F::Vehicle) || (light.Flags & F::Emergency)) return;
        const bool amber = light.HalfSpacing == 0.f && light.Color[0] > light.Color[1]*1.15f && light.Color[1] > light.Color[0]*0.15f &&
            light.Color[1] > light.Color[2]*1.8f;
        const uint32_t key = (light.Flags & F::Spot) && !(light.Flags & F::Fill) ? uint32_t(light.Pad[0]) : 0u;
        if (!amber && !key) return;
        const uint32_t channel = key ? (key-1u)&7u : 0u;
        const bool rearPair = key && (!amber || channel >= 4u) && RearLampPair(light,channel);
        const bool rear = channel >= 4u || (!amber && IsBrakeProjection(light));
        if (channel >= 2u || rear) light.HalfSpacing = 0.f;
        const Point origin{light.Position[0],light.Position[1],light.Position[2]};
        float best = key ? 1.5f*1.5f : 0.75f*0.75f;
        auto distanceSquared = [](Point a, Point b)
        {
            const float x=a.x-b.x, y=a.y-b.y, z=a.z-b.z;
            return x*x+y*y+z*z;
        };
        auto tryLamp = [&](Point at, float spacing)
        {
            const float distance = distanceSquared(at,origin);
            if (!(distance < best)) return;
            best = distance;
            light.Position[0] = at.x;
            light.Position[1] = at.y;
            light.Position[2] = at.z;
            light.HalfSpacing = spacing;
        };
        for (const auto& car : vehicles)
        {
            if (key && (!car.ownerKey || (key-1u)/8u != (car.ownerKey-1u)/8u)) continue;
            if (amber && !rear)
            {
                for (unsigned j=4; j<8; ++j)
                    if (car.valid & (1u<<j)) tryLamp(car.positions[j],0.f);
                continue;
            }
            const unsigned first = rear ? 2u : 0u;
            const Point a = car.positions[first], b = car.positions[first+1];
            const bool both = ((car.valid>>first)&3u)==3u;
            // Keep the native centre if either rear anchor is unavailable.
            // Snapping a centred beam to the nearest lamp flips sides under
            // small pose differences between the draw and the scene snapshot.
            if (rearPair && !both) continue;
            if ((rearPair || light.HalfSpacing > 0.f) && both)
            {
                const float half = std::sqrt(distanceSquared(a,b))*0.5f;
                if (half >= 0.15f && half <= 1.6f)
                    tryLamp({(a.x+b.x)*0.5f,(a.y+b.y)*0.5f,(a.z+b.z)*0.5f},half);
            }
            else
            {
                if (car.valid & (1u<<first)) tryLamp(a,0.f);
                if (car.valid & (2u<<first)) tryLamp(b,0.f);
            }
        }
    }
}
