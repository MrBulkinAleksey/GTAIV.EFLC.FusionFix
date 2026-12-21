#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace RenderScene
{
    // Game time can pause, wrap or jump after a load. Use consecutive
    // frames to detect cuts and a separate 10 Hz clock for wake impulses.
    class WaterWakeClock
    {
        uint32_t previous = 0, sampled = 0;
        bool started = false;

    public:
        struct Step { bool reset, sample; };

        Step Advance(uint32_t now, bool continuous)
        {
            const bool reset = !started || !continuous || now - previous > 500u;
            previous = now;
            started = true;
            if (reset) sampled = now;
            else
            {
                const uint32_t elapsed = now - sampled;
                if (elapsed < 100u) return {false, false};
                // Retain the fractional interval without replaying missed
                // impulses at the same position after a slow frame.
                sampled = now - elapsed % 100u;
            }
            return {reset, true};
        }
    };

    // Fixed world spacing. Moving the origin retains the overlapping
    // interior and leaves a zero border for the four-neighbour stencil.
    class WaterWakeField
    {
    public:
        static constexpr int Side = 96;
        static constexpr float Cell = 0.75f;

        struct Grid
        {
            float origin[2], scale, active;
            uint16_t slope[Side*Side];

            size_t UploadBytes() const { return active ? sizeof(Grid) : offsetof(Grid,slope); }
        } grid{};

        explicit WaterWakeField(bool large, uint32_t time)
            : cell(large ? 2.5f : Cell), step(large ? 100u : 33u),
              decay(large ? 0.986f : 0.965f), lifetime(large ? 22000u : 4500u), tick(time) {}

        void Centre(float x, float y)
        {
            const int nextX = int(std::floor(x/cell)) - Side/2;
            const int nextY = int(std::floor(y/cell)) - Side/2;
            if (nextX == ox && nextY == oy) return;
            if (active)
            {
                const int dx = nextX - ox, dy = nextY - oy;
                Shift(h,dx,dy);
                Shift(v,dx,dy);
                if (cell == Cell) Shift(foam,dx,dy);
                slopesDirty = foamDirty = true;
            }
            ox = nextX;
            oy = nextY;
        }

        void Push(float x, float y, float amount, float bubbles = 0.f)
        {
            const int i = int(std::round(x/cell)) - ox, j = int(std::round(y/cell)) - oy;
            if (i < 2 || j < 2 || i >= Side-2 || j >= Side-2) return;
            const int k = j*Side+i;
            v[k] += amount;
            if (cell == Cell && bubbles > 0.f)
            {
                foam[k] = (std::min)(1.f,foam[k]+bubbles);
                foamDirty = true;
            }
            for (int d : {-Side,Side,-1,1}) v[k+d] -= amount*0.25f;
            lastPush = tick;
            active = true;
        }

        // Both layers use the same stencil in grid cells. Derive world
        // radii here so the large swell keeps its wider footprint.
        void PushBlast(float x, float y, bool extended)
        {
            Push(x,y,-0.1f,extended ? 0.65f : 0.f);
            const auto ring = [&](int count, float angleStep, float radius, float amount, float bubbles)
            {
                for (int j = 0; j < count; ++j)
                {
                    const float angle = j * angleStep;
                    Push(x + radius*std::cos(angle),y + radius*std::sin(angle),amount,bubbles);
                }
            };
            if (extended) ring(24,0.2617994f,3.5f*cell,-0.014f,0.42f);
            ring(12,0.5235988f,2.f*cell,0.042f,0.f);
        }

        void Advance(uint32_t time)
        {
            if (active && time - lastPush >= lifetime)
            {
                std::fill_n(h,Side*Side,0.f);
                std::fill_n(v,Side*Side,0.f);
                if (cell == Cell) std::fill_n(foam,Side*Side,0.f);
                active = false;
                slopesDirty = foamDirty = true;
            }
            grid.active = active ? 1.f : 0.f;
            if (!active)
            {
                tick = time;
                return;
            }
            if (time - tick > 8u*step) tick = time - 8u*step;
            if (time - tick >= step)
            {
                do Step(); while (time - tick >= step);
                slopesDirty = foamDirty = true;
            }
            if (!slopesDirty) return;
            slopesDirty = false;
            grid.origin[0] = ox * cell;
            grid.origin[1] = oy * cell;
            grid.scale = 1.f/cell;
            auto encode = [](float slope) { return uint16_t(std::round(std::clamp(128.f + 650.f*slope, 0.f, 255.f))); };
            for (int k = Side; k < Side*(Side-1); ++k)
                grid.slope[k] = encode(h[k-1]-h[k+1]) | (encode(h[k-Side]-h[k+Side]) << 8);
        }

        // The near field owns a persistent 48x48 packed foam plane.
        void UpdateFoam(uint32_t (&words)[288])
        {
            if (!active || !foamDirty || cell != Cell) return;
            foamDirty = false;
            std::fill_n(words,288,0u);
            for (int i = 0; i < 48*48; ++i)
            {
                const auto* f = foam + 2*(i%48 + Side*(i/48));
                const float density = (f[0]+f[1]+f[Side]+f[Side+1])*0.25f;
                words[i/8] |= uint32_t(std::round(density*15.f)) << (4*(i%8));
            }
        }

    private:
        const float cell;
        const uint32_t step;
        const float decay;
        const uint32_t lifetime;
        float h[Side*Side]{}, v[Side*Side]{}, foam[Side*Side]{};
        int ox = 0, oy = 0;
        uint32_t tick, lastPush = 0;
        bool active = false, slopesDirty = true, foamDirty = true;

        static void Shift(float* values, int dx, int dy)
        {
            const int begin = (std::max)(1,1-dx);
            const int end = (std::min)(Side-1,Side-1-dx);
            if (begin >= end || dy <= 2-Side || dy >= Side-2)
            {
                std::fill_n(values,Side*Side,0.f);
                return;
            }
            // Read each source row before overwriting it. Horizontal
            // movement alone can overlap within the row.
            for (int row = 1; row < Side-1; ++row)
            {
                const int y = dy < 0 ? Side-1-row : row;
                float* dest = values + y*Side;
                if (y+dy <= 0 || y+dy >= Side-1)
                {
                    std::fill_n(dest,Side,0.f);
                    continue;
                }
                std::memmove(dest+begin,values+(y+dy)*Side+(begin+dx),(end-begin)*sizeof(float));
                std::fill_n(dest,begin,0.f);
                std::fill(dest+end,dest+Side,0.f);
            }
        }

        void Step()
        {
            for (int y = 1; y < Side-1; ++y)
                for (int x = 1; x < Side-1; ++x)
                {
                    const int k = y*Side+x;
                    const float laplace = h[k-1]+h[k+1]+h[k-Side]+h[k+Side]-4*h[k];
                    const float damping = x < 5 || x >= Side-5 || y < 5 || y >= Side-5 ? 0.68f : decay;
                    // Longer waves travel faster. Both coefficients stay below the 2D stability limit.
                    const float propagation = cell > Cell ? 0.19f : 0.105f;
                    v[k] = std::clamp((v[k]+propagation*laplace)*damping,-0.10f,0.10f);
                    if (cell == Cell)
                    {
                        const float crest = (std::max)(0.f,-laplace-0.09f);
                        foam[k] = std::clamp(foam[k]*0.978f + 1.8f*crest,0.f,1.f);
                    }
                }
            for (int k = 0; k < Side*Side; ++k)
                h[k] = std::clamp(h[k]+v[k],-0.18f,0.18f);
            tick += step;
        }
    };
}
