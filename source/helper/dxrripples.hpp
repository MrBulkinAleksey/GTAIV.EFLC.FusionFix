#pragma once

#include <algorithm>
#include <cmath>
#include <memory>
#include <cstdint>
#include <unordered_map>
#include "dxrscene.hpp"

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
        };
        struct Impulse
        {
            Source origin;
            float amplitude;
        };
        std::unordered_map<uint32_t, Source> previous;
        std::vector<Impulse> waves;
        uint32_t last = 0;

        // Double-buffered, 0.75 m water-height grid. Shift by whole cells
        // when the eye moves, retaining world-aligned wakes in the overlap.
        static constexpr int Side = 96;
        static constexpr float Cell = 0.75f;
        struct Field
        {
            float h[Side*Side]{}, v[Side*Side]{}, tmp[Side*Side]{};
            int ox = 0, oy = 0;
            uint32_t tick = 0, activeUntil = 0;
            void Move(int x, int y)
            {
                if (x == ox && y == oy) return;
                for (auto* values : {h,v})
                {
                    std::fill_n(tmp,Side*Side,0.f);
                    for (int j = 0; j < Side; ++j)
                        for (int i = 0; i < Side; ++i)
                        {
                            int u = x+i-ox, w = y+j-oy;
                            if (u >= 0 && u < Side && w >= 0 && w < Side) tmp[j*Side+i] = values[w*Side+u];
                        }
                    std::copy_n(tmp,Side*Side,values);
                }
                ox = x;
                oy = y;
            }
            void Push(float x, float y, float amount)
            {
                int i = int(std::round(x/Cell)) - ox, j = int(std::round(y/Cell)) - oy;
                if (i < 2 || j < 2 || i >= Side-2 || j >= Side-2) return;
                int k = j*Side+i;
                v[k] += amount;
                for (int d : {-Side,Side,-1,1}) v[k+d] -= amount*0.25f;
                activeUntil = tick + 4500;
            }
            void Step()
            {
                for (int y = 1; y < Side-1; ++y)
                    for (int x = 1; x < Side-1; ++x)
                    {
                        const int k = y*Side+x;
                        const float laplace = h[k-1]+h[k+1]+h[k-Side]+h[k+Side]-4*h[k];
                        const float damping = x < 5 || x >= Side-5 || y < 5 || y >= Side-5 ? 0.68f : 0.965f;
                        v[k] = std::clamp((v[k]+0.12f*laplace)*damping,-0.10f,0.10f);
                    }
                for (int k = 0; k < Side*Side; ++k)
                    h[k] = std::clamp(h[k]+v[k],-0.18f,0.18f);
                tick += 33;
            }
        };
        std::unique_ptr<Field> field;

    public:
        struct Surface
        {
            float origin[2], scale, active;
            uint16_t slope[Side*Side];
        } surface{};
        static_assert(sizeof(Surface) == 18448);

        struct Data
        {
            float impulses[32][4]; // xyz world position, signed age (negative for pedestrians)
            float amplitudes[32];
            uint32_t masks[1024];
            uint32_t padding[32];
        } data{};
        static_assert(sizeof(Data) == 4864);

        uint32_t Prepare(const DxrScene::Scene& scene, const float* eye, const float* grid, uint32_t time, bool reset)
        {
            if (!field || reset || time-last > 500u)
            {
                field = std::make_unique<Field>();
                field->tick = time;
                waves.clear();
                previous.clear();
            }
            field->Move(int(std::floor(eye[0]/Cell))-Side/2,int(std::floor(eye[1]/Cell))-Side/2);
            if (time - last >= 100u || previous.empty())
            {
                last = time;
                std::erase_if(previous, [&](const auto& pair) { return time - pair.second.time > 350u; });
                for (const auto& inst : scene.MovingInstances())
                {
                    namespace I = RayTracingSceneProtocol::InstanceFlags;
                    if (!inst.Owner || !inst.Contact || !(inst.Flags & (I::Ped | I::Vehicle)) || (inst.Flags & I::VehiclePart)) continue;
                    Source p{inst.Transform[0][3], inst.Transform[1][3], inst.WaterZ, time};
                    const float x = p.x - eye[0], y = p.y - eye[1];
                    if (!(x*x + y*y < 96*96 && std::isfinite(p.z))) continue;
                    auto [it, inserted] = previous.try_emplace(inst.Owner, p);
                    if (inserted || it->second.time == time) continue;
                    const Source old = it->second;
                    it->second = p;
                    const float dx = p.x - old.x, dy = p.y - old.y;
                    const float speed = std::sqrt(dx*dx + dy*dy) * 1000.f / float(time - old.time);
                    const auto kind = inst.Contact;
                    if (!(speed < 50.f) || std::abs(p.z - old.z) > 2.f) continue;
                    if (kind == 4u)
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
                    const bool ped = kind == 1 || kind == 2;
                    if (speed < 0.3f && kind != 2u) continue;
                    const float strength = ped ? -0.035f * std::clamp(speed/2.f,0.25f,1.f) :
                        0.075f * (std::min)(1.f, speed / 6.f);
                    if (kind == 3 && speed > 0.3f)
                    {
                        const float inv = 1.f/std::sqrt(dx*dx+dy*dy);
                        for (float side : {-1.f,1.f})
                            field->Push(p.x-(dx*1.6f+side*dy)*inv,p.y-(dy*1.6f-side*dx)*inv,strength);
                    }
                    else field->Push(p.x,p.y,strength*0.62f);
                    waves.push_back({p, strength});
                }
            }
            surface.active = int32_t(field->activeUntil-time) > 0 ? 1.f : 0.f;
            if (surface.active)
            {
                if (time - field->tick > 264u) field->tick = time - 264u;
                while (time - field->tick >= 33u) field->Step();
                surface.origin[0] = field->ox * Cell;
                surface.origin[1] = field->oy * Cell;
                surface.scale = 1.f/Cell;
                const auto* h = field->h;
                auto encode = [](float slope) { return uint16_t(std::clamp(128.f + 650.f*slope, 0.f, 255.f)); };
                for (int k = Side; k < Side*(Side-1); ++k)
                    surface.slope[k] = encode(h[k-1]-h[k+1]) | (encode(h[k-Side]-h[k+Side]) << 8);
            }
            else
            {
                field->tick = time;
                if (field->activeUntil)
                {
                    field->activeUntil = 0;
                    std::fill_n(field->h, Side*Side, 0.f);
                    std::fill_n(field->v, Side*Side, 0.f);
                }
            }
            std::erase_if(waves, [&](const auto& w) { return time - w.origin.time >= 1400u; });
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
