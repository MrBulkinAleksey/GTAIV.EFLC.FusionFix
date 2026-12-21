#pragma once

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <cstdint>
#include <unordered_map>
#include "dxrscene.hpp"
#include "renderer/water_wake.hpp"

namespace DxrReflections
{
    // Bounded analytic wavefronts in world space. A vehicle contributes once,
    // regardless of the number of meshes, wheels or visible water pixels.
    class Ripples
    {
        struct Source
        {
            float x, y, z;
            uint32_t time;
            float height;
            uint32_t kind;
        };
        struct Impulse
        {
            Source origin;
            float amplitude;
            float heading = 0.f;
            bool hull = false;
        };
        std::unordered_map<uint32_t, Source> previous;
        std::vector<Impulse> waves;
        // Samples retain their original track even after a turn or despawn.
        struct Trail
        {
            float x, y, nx, ny, speed, strength;
            uint32_t born;
            float width;
        };
        Trail trails[256]{};
        unsigned nextTrail = 0;
        uint32_t consumed[8]{};

        using Field = RenderScene::WaterWakeField;
        std::unique_ptr<Field> field, swell;

    public:
        struct Surface { Field::Grid nearWater, farWater; };
        static_assert(sizeof(Surface) == 36896);

        void UploadSurface(uint8_t* dst) const
        {
            // The shader tests each header before reading the slopes.
            std::memcpy(dst,&field->grid,field->grid.UploadBytes());
            std::memcpy(dst+offsetof(Surface,farWater),&swell->grid,swell->grid.UploadBytes());
        }

        struct Data
        {
            float impulses[32][4]; // xyz world position, signed age (negative for pedestrians)
            float amplitudes[32];
            uint32_t masks[1024];
            uint32_t sprayMotion[32];
        } data{};
        static_assert(sizeof(Data) == 4864);

        struct Details
        {
            uint32_t foam[288]; // 48 x 48, four bits per cell
            uint32_t tiles[256]; // 16 x 16 screen tiles, one bit per spray source
        } details{};
        static_assert(sizeof(Details) == 2176);

        void UploadDetails(uint8_t* dst, bool spray) const
        {
            if (field->grid.active) std::memcpy(dst,details.foam,sizeof(details.foam));
            if (spray) std::memcpy(dst+offsetof(Details,tiles),details.tiles,sizeof(details.tiles));
        }

        bool PrepareDetails(const float* eye, const float clip[4][4])
        {
            field->UpdateFoam(details.foam);
            if (waves.empty()) return false;
            std::fill_n(details.tiles,256,0u);
            bool visible = false;
            for (uint32_t i = 0; i < waves.size(); ++i)
            {
                const auto& w = waves[i];
                if (w.amplitude < 0.045f || data.impulses[i][3] >= 0.8f) continue;
                const float x = w.origin.x-eye[0], y = w.origin.y-eye[1], z = w.origin.z-eye[2];
                if (x*x+y*y+z*z > 45.f*45.f) continue;
                auto project = [&](int row) { return x*clip[row][0]+y*clip[row][1]+z*clip[row][2]; };
                const float depth = project(3);
                constexpr float radius = 3.f;
                if (depth <= -radius) continue;
                int lo[2]{}, hi[2]{15,15};
                if (depth > radius)
                    for (int a = 0; a < 2; ++a)
                    {
                        const float center = project(a)/depth * (a ? -1.f : 1.f);
                        const auto* r = clip[a];
                        const float scale = std::sqrt(r[0]*r[0]+r[1]*r[1]+r[2]*r[2]);
                        const float extent = (scale+std::abs(center))*radius/(depth-radius)+0.01f;
                        lo[a] = int(std::clamp((1.f+center-extent)*8.f,0.f,16.f));
                        hi[a] = int(std::clamp((1.f+center+extent)*8.f+1.f,0.f,16.f))-1;
                    }
                data.sprayMotion[i] = (w.origin.time & 65535u) << 16;
                if (w.hull) data.sprayMotion[i] |= 32768u | (uint32_t((w.heading+3.141593f)*5215.f) & 32767u);
                for (int v = lo[1]; v <= hi[1]; ++v)
                    for (int u = lo[0]; u <= hi[0]; ++u)
                    {
                        details.tiles[v*16+u] |= 1u << i;
                        visible = true;
                    }
            }
            return visible;
        }

        uint32_t Prepare(const DxrScene::Scene& scene, const float* eye, const float* grid, uint32_t time,
            RenderScene::WaterWakeClock::Step update, const RenderScene::Effects& effects)
        {
            if (!field || update.reset)
            {
                field = std::make_unique<Field>(false,time);
                swell = std::make_unique<Field>(true,time);
                waves.clear();
                std::fill_n(trails,256,Trail{});
                nextTrail = 0;
                previous.clear();
            }
            const bool extended = !(effects.Paint.DisabledQuality & 64u);
            for (auto* layer : {field.get(),swell.get()})
                layer->Centre(eye[0],eye[1]);
            for (unsigned i=0;i<8;++i)
            {
                const auto& b=effects.Blasts[i];
                const auto serial=uint32_t(b[3]);
                if (!serial || consumed[i]==serial) continue;
                consumed[i]=serial;
                if (update.reset) continue;
                Source contact{b[0],b[1],b[2],time,0.f,8u};
                waves.push_back({contact,0.16f});
                for (auto layer:{field.get(),swell.get()})
                {
                    layer->Push(b[0],b[1],-0.1f,extended ? 0.65f : 0.f);
                    if (extended)
                    {
                        for (int j=0; j<24; ++j)
                        {
                            const float angle = j*0.2617994f;
                            const float radius = 3.5f*layer->cell;
                            layer->Push(b[0]+radius*std::cos(angle),b[1]+radius*std::sin(angle),-0.014f,0.42f);
                        }
                    }
                    for (int j=0;j<12;++j)
                    {
                        const float angle=j*0.5235988f;
                        layer->Push(b[0]+2.f*layer->cell*std::cos(angle),b[1]+2.f*layer->cell*std::sin(angle),0.042f);
                    }
                }
            }
            if (update.sample)
            {
                if (extended)
                {
                    for (auto& sample : trails)
                    {
                        if (!sample.strength) continue;
                        const float age = float(time-sample.born)*0.001f;
                        if (age >= 6.f) { sample.strength = 0.f; continue; }
                        const float width = sample.width + age*sample.speed;
                        const float fade = 1.f-age/6.f;
                        const float amplitude = sample.strength*fade*fade;
                        for (float side : {-1.f,1.f})
                        {
                            const float x = sample.x + side*sample.nx*width;
                            const float y = sample.y + side*sample.ny*width;
                            field->Push(x,y,0.08f*amplitude,0.85f*amplitude);
                            swell->Push(x,y,0.045f*amplitude);
                        }
                    }
                }
                std::erase_if(previous, [&](const auto& pair) { return time - pair.second.time > 350u; });
                for (const auto& inst : scene.MovingInstances())
                {
                    namespace W = RenderScene::WaterContact;
                    const auto kind = inst.Contact & W::KindMask;
                    if (!inst.Owner || !kind || kind > W::Airborne || (inst.Flags & RenderScene::InstanceFlags::ArticulatedPart)) continue;
                    Source p{inst.Transform[0][3], inst.Transform[1][3], inst.WaterZ, time, inst.Transform[2][3]-inst.WaterZ, kind};
                    const float x = p.x - eye[0], y = p.y - eye[1];
                    if (!(x*x + y*y < 96*96 && std::isfinite(p.z))) continue;
                    auto [it, inserted] = previous.try_emplace(inst.Owner, p);
                    if (inserted || it->second.time == time) continue;
                    const Source old = it->second;
                    it->second = p;
                    const float dx = p.x - old.x, dy = p.y - old.y;
                    const float speed = std::sqrt(dx*dx + dy*dy) * 1000.f / float(time - old.time);
                    if (!(speed < 50.f) || std::abs(p.z - old.z) > 2.f) continue;
                    if (kind == W::Airborne) continue;
                    const float fall = (old.height - p.height)*1000.f / float(time-old.time);
                    if (old.kind == W::Airborne && kind != W::Downwash && fall > 1.2f && fall < 45.f)
                    {
                        const float impact = std::clamp(fall * 0.012f,0.025f,0.12f);
                        field->Push(p.x,p.y,impact,impact*8.f);
                        swell->Push(p.x,p.y,impact*0.55f);
                        waves.push_back({p,impact});
                    }
                    if (kind == W::Downwash)
                    {
                        const float intensity = std::clamp(1.f-(inst.Transform[2][3]-inst.WaterZ)/23.f,0.f,1.f);
                        for (int j = 0; j < 12; ++j)
                        {
                            const float angle = float(j)*0.523599f + float(time%4000)*0.00157f;
                            const float radius = 2.5f + float(j%3);
                            field->Push(p.x + radius*std::cos(angle),p.y + radius*std::sin(angle),
                                (j & 1 ? 0.025f : -0.025f)*intensity);
                        }
                        continue;
                    }
                    const bool swimmer = kind == W::Wade || kind == W::Swim;
                    if (speed < 0.3f && kind != W::Swim) continue;
                    const float strength = swimmer ? -0.035f * std::clamp(speed/2.f,0.25f,1.f) :
                        0.075f * (std::min)(1.f, speed / 6.f);
                    if (kind == W::Hull && speed > 0.3f)
                    {
                        const float inv = 1.f/std::sqrt(dx*dx+dy*dy);
                        const float ux = dx*inv, uy = dy*inv;
                        float ax = ux, ay = uy, aft = 1.6f, width = 1.f;
                        const float fx = inst.Transform[0][1], fy = inst.Transform[1][1];
                        const float len = std::sqrt(fx*fx+fy*fy);
                        const bool shaped = (inst.Contact >> 8) && len > 0.01f && std::isfinite(len);
                        if (shaped)
                        {
                            // Use the trailing end even in reverse. Existing trail
                            // samples keep their own heading and half width.
                            const bool reverse = ux*fx+uy*fy < 0.f;
                            const float direction = reverse ? -1.f : 1.f;
                            ax = direction*fx/len;
                            ay = direction*fy/len;
                            aft = float((inst.Contact >> (reverse ? 24 : 16)) & 255u)*0.1f;
                            width = (std::max)(0.25f,float((inst.Contact >> 8) & 255u)*0.01f);
                        }
                        const float sternX = p.x-ax*aft, sternY = p.y-ay*aft;
                        if (extended && speed > 2.f)
                            trails[nextTrail++ % 256u] = {sternX,sternY,-ay,ax,
                                (std::min)(4.8f,0.354f*speed),strength,time,width+0.2f};
                        // Deposit along the swept track so fast hulls leave a
                        // continuous pair of waves instead of isolated dots.
                        const int steps = std::clamp(int(std::ceil(1.f/(inv*Field::Cell))),1,8);
                        for (float side : {-1.f,1.f})
                        {
                            for (int j = 0; j < steps; ++j)
                            {
                                const float t = float(j)/steps;
                                const float tx = sternX-dx*t, ty = sternY-dy*t;
                                const float spread = width+0.65f*t;
                                field->Push(tx-side*ay*spread,ty+side*ax*spread,strength/steps,8.f*strength);
                                if (side > 0.f) field->Push(tx,ty,-strength/steps,5.f*strength);
                            }
                            swell->Push(sternX-ux*1.4f-side*ay*(width+1.f),
                                sternY-uy*1.4f+side*ax*(width+1.f),strength*0.8f);
                        }
                        if (shaped) { p.x = sternX; p.y = sternY; }
                    }
                    else field->Push(p.x,p.y,strength*0.62f);
                    waves.push_back({p, strength, kind == W::Hull ? std::atan2(dy,dx) : 0.f, kind == W::Hull});
                }
            }
            field->Advance(time);
            swell->Advance(time);
            std::erase_if(waves, [&](const auto& w) { return time - w.origin.time >= 1400u; });
            if (waves.empty()) return 0u;
            // Prefer nearby bodies close to sea level. The shader checks the actual water height.
            auto score = [&](const auto& w) {
                const auto& p = w.origin;
                const float dx = p.x - eye[0], dy = p.y - eye[1];
                return dx*dx + dy*dy + 100*p.z*p.z + float(time - p.time) * 0.25f;
            };
            if (waves.size() > 32)
            {
                std::partial_sort(waves.begin(), waves.begin()+32, waves.end(),
                    [&](const auto& a, const auto& b) { return score(a) < score(b); });
                waves.resize(32);
            }
            std::fill_n(data.masks, 1024, 0u);
            for (uint32_t i = 0; i < waves.size(); ++i)
            {
                const auto& p = waves[i].origin;
                const float age = float(time - p.time + 1u) * 0.001f;
                data.impulses[i][0] = p.x;
                data.impulses[i][1] = p.y;
                data.impulses[i][2] = p.z;
                data.impulses[i][3] = waves[i].amplitude < 0 ? -age : age;
                data.amplitudes[i] = std::abs(waves[i].amplitude);
                const int x = int(std::floor((p.x - grid[0] - 64) / 8));
                const int y = int(std::floor((p.y - grid[1] - 64) / 8));
                for (int v = (std::max)(0,y-1); v <= (std::min)(31,y+1); ++v)
                    for (int u = (std::max)(0,x-1); u <= (std::min)(31,x+1); ++u)
                        data.masks[v*32+u] |= 1u << i;
            }
            return uint32_t(waves.size());
        }
    };
}
