#pragma once

#include "raytracing_scene_protocol.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <span>
#include <vector>

namespace RayTracingSceneProtocol
{
    // Shared by cars using the same resolved mesh list. A windscreen can
    // use the glass effect without sharing an atlas with a lamp.
    struct VehicleMeshInfo
    {
        std::vector<uintptr_t> lampTextures;
        bool skinned = false, world = false;

        void Add(uint32_t flags, uintptr_t texture, bool hasSkin, bool worldGeometry)
        {
            skinned |= hasSkin;
            world |= worldGeometry;
            if ((flags & InstanceFlags::VehicleLamp) && texture &&
                std::ranges::find(lampTextures,texture) == lampTextures.end())
                lampTextures.push_back(texture);
        }

        bool LensGlass(uint32_t flags, uintptr_t texture) const
        {
            return (flags & InstanceFlags::ThinGlass) && texture &&
                std::ranges::find(lampTextures,texture) != lampTextures.end();
        }
    };

    struct VehicleLamps
    {
        struct Point { float x, y, z; };
        uint32_t ownerKey = 0;
        uint32_t valid = 0;
        Point positions[8]{}; // front pair, rear pair, four indicators
        Point frontOffset{}; // world-space clearance for the projected beam only
    };

    // Model space is +Y forward. Only a lip directly below the lens
    // can set the projection plane. Ignore the hood, ground and outliers.
    inline float FrontBeamClearance(VehicleLamps::Point lens, std::span<const std::array<float,3>> positions)
    {
        float forward = 0.f;
        for (const auto& p : positions)
        {
            const float depth = p[1]-lens.y, drop = lens.z-p[2];
            // Clear downward rays up to about 68 degrees. A lower lip
            // needs less setback compensation than a recessed lens.
            if (depth > 0.f && depth <= 0.40f && drop >= 0.f && drop <= 0.25f &&
                std::abs(p[0]-lens.x) <= 0.16f)
                forward = (std::max)(forward,depth-0.4f*drop);
        }
        return (std::min)(forward,0.30f);
    }

    inline unsigned HeadlightSprites(const Light& light, const float (&eye)[3], Billboard (&sprites)[2])
    {
        namespace F = LightFlags;
        constexpr auto front = F::Vehicle | F::Spot;
        if ((light.Flags & (front | F::Emergency | F::Fill)) != front || IsBrakeProjection(light)) return 0;
        const auto& d = light.Direction;
        const float x = eye[0]-light.Position[0], y = eye[1]-light.Position[1], z = eye[2]-light.Position[2];
        const float distance = std::sqrt(x*x+y*y+z*z);
        if (!(distance > 55.f && distance < 500.f)) return 0;
        const float facing = (x*d[0]+y*d[1]+z*d[2])/distance;
        const float edge = (std::max)(light.OuterCos,0.f);
        if (!(facing > edge)) return 0;
        const float gain = std::clamp((facing-edge)/(std::max)(0.01f,light.InnerCos-edge),0.f,1.f) *
            std::clamp((distance-55.f)/20.f,0.f,1.f) * std::clamp((500.f-distance)/100.f,0.f,1.f);
        const float horizontal = std::sqrt(d[0]*d[0]+d[1]*d[1]);
        const bool split = light.HalfSpacing > 0.f && horizontal > 0.01f;
        const unsigned count = split ? 2u : 1u;
        for (unsigned i=0; i<count; ++i)
        {
            auto& b = sprites[i];
            b = {};
            const float shift = split ? (i ? -1.f : 1.f)*light.HalfSpacing/horizontal : 0.f;
            for (int k=0; k<3; ++k)
            {
                b.Position[k] = light.Position[k] + 0.06f*d[k];
                b.Color[k] = light.Color[k];
            }
            // Match the traced apertures: the first offset is along (dy, -dx).
            b.Position[0] += shift*d[1];
            b.Position[1] -= shift*d[0];
            b.Radius = (std::max)(0.18f,distance*0.0015f);
            const float coverage = 0.18f/b.Radius;
            b.Opacity = gain*coverage*coverage*0.65f/float(count);
            b.Flags = BillboardFlags::Atmospheric;
        }
        return count;
    }

    // A native light bar can submit its point light even when the corona
    // renderer culls the matching quad. Never put a visible bulb at the
    // elevated light position. Use a current, confirmed emitter instead.
    inline bool EmergencySprite(const float (&at)[3], std::span<const Light> lights,
        std::span<const Sprite> submitted, Sprite& out)
    {
        const auto d2 = [&](const float* pos) {
            const float x = at[0]-pos[0], y = at[1]-pos[1], z = at[2]-pos[2];
            return x*x+y*y+z*z;
        };
        for (const auto& s : submitted)
            if (d2(s.Position) < 0.04f*0.04f) return false;
        float best = 1.5f*1.5f;
        const Light* source = nullptr;
        for (const auto& l : lights)
        {
            if (!(l.Flags & LightFlags::Emergency)) continue;
            const float r = d2(l.Position);
            if (!(r < best)) continue;
            source = &l;
            best = r;
        }
        if (!source) return false;
        const auto& c = source->Color;
        const float peak = (std::max)({c[0],c[1],c[2]});
        if (!(peak > 0.f) || !std::isfinite(peak)) return false;
        out = {};
        out.Radius = 0.14f;
        out.Opacity = 1.f;
        for (unsigned k=0;k<3;++k)
        {
            out.Position[k] = at[k];
            out.Color[k] = c[k]*(std::min)(1.f,8.f/peak);
        }
        return true;
    }

    constexpr bool RearLampPair(const Light& light, uint32_t channel)
    {
        // VehicleBeamHistoryKey preserves the exact submission when the
        // shadow adapter is active. Stock CE uses the same key for both
        // paths, with a wide (~89 degree) or single (~54 degree) cone.
        return channel == 6u || (channel < 2u && IsBrakeProjection(light) && light.OuterCos < 0.4f);
    }

    constexpr bool IsAmberLamp(const Light& light)
    {
        return light.HalfSpacing == 0.f && light.Color[0] > light.Color[1]*1.15f &&
            light.Color[1] > light.Color[0]*0.15f && light.Color[1] > light.Color[2]*1.8f;
    }

    // Native indicators are short, untextured spots (2.5 m in the capture).
    // Preserve the submitted blink envelope. Channels 2..6 identify explicit
    // headlamp and tail lamp projections even when a mod tints them amber.
    constexpr float VehicleSpotGain(const Light& light, bool hasProjectorTexture)
    {
        const auto key = uint32_t(light.Pad[0]);
        const bool beamChannel = key && ((key-1u)&7u) >= 2u;
        if (!hasProjectorTexture && !beamChannel && light.InverseRadius > 1.f/8.f &&
            !(light.Flags & LightFlags::Emergency) && IsAmberLamp(light))
            return 1.f;
        return 2.4f;
    }

    // Update the projection and return the physical aperture for distant sprites.
    inline Light BindVehicleLamps(Light& light, std::span<const VehicleLamps> vehicles)
    {
        namespace F = LightFlags;
        using Point = VehicleLamps::Point;
        if (!(light.Flags & F::Vehicle) || (light.Flags & F::Emergency)) return light;
        const bool amber = IsAmberLamp(light);
        const uint32_t key = (light.Flags & F::Spot) && !(light.Flags & F::Fill) ? uint32_t(light.Pad[0]) : 0u;
        if (!amber && !key) return light;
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
        Point correction{};
        auto tryLamp = [&](Point at, float spacing, Point offset = {})
        {
            const float distance = distanceSquared(at,origin);
            if (!(distance < best)) return;
            best = distance;
            correction = offset;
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
            const Point offset = rear ? Point{} : car.frontOffset;
            const bool both = ((car.valid>>first)&3u)==3u;
            // Keep the native centre if either rear anchor is unavailable.
            // Snapping a centred beam to the nearest lamp flips sides under
            // small pose differences between the draw and the scene snapshot.
            if (rearPair && !both) continue;
            if ((rearPair || light.HalfSpacing > 0.f) && both)
            {
                const float half = std::sqrt(distanceSquared(a,b))*0.5f;
                if (half >= 0.15f && half <= 1.6f)
                    tryLamp({(a.x+b.x)*0.5f,(a.y+b.y)*0.5f,(a.z+b.z)*0.5f},half,offset);
            }
            else
            {
                if (car.valid & (1u<<first)) tryLamp(a,0.f,offset);
                if (car.valid & (2u<<first)) tryLamp(b,0.f,offset);
            }
        }
        const Light aperture = light;
        light.Position[0] += correction.x;
        light.Position[1] += correction.y;
        light.Position[2] += correction.z;
        return aperture;
    }
}
