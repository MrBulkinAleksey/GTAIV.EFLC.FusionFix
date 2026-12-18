#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace RenderScene
{
    // One 6 m key per tile inside the 384 m light grid. The coarse grid
    // remains authoritative for direct shadows. Only short-lived diffuse
    // lighting uses this finer footprint for lights and moving casters.
    struct IrradianceGrid
    {
        static constexpr int Side = 64;
        uint32_t cells[Side*Side]{};

        void Add(float x, float y, uint32_t hash)
        {
            // Coordinates relative to the light grid origin. Expand by
            // six metres on every side, including across coarse boundaries.
            if (!(x>=-6.f && y>=-6.f && x<390.f && y<390.f)) return;
            const int cx = int(std::floor(x/6.f)), cy = int(std::floor(y/6.f));
            for (int j=(std::max)(0,cy-1);j<=(std::min)(Side-1,cy+1);++j)
                for (int i=(std::max)(0,cx-1);i<=(std::min)(Side-1,cx+1);++i)
                    cells[j*Side+i] += hash;
        }
        // Clip before converting even when a large finite radius overflows
        // a bound. All callers supply finite positions and nonnegative extents.
        void AddBounds(float left, float bottom, float right, float top, uint32_t hash)
        {
            auto cell=[](float v) { return int(std::clamp(std::floor(v/6.f),-1.f,float(Side))); };
            const int x0=(std::max)(0,cell(left)), x1=(std::min)(Side-1,cell(right));
            const int y0=(std::max)(0,cell(bottom)), y1=(std::min)(Side-1,cell(top));
            for (int j=y0;j<=y1;++j)
                for (int i=x0;i<=x1;++i) cells[j*Side+i]+=hash;
        }
        void AddLight(float x, float y, float radius, uint32_t key)
        {
            if (!(radius>0.f && std::isfinite(radius) && std::isfinite(x) && std::isfinite(y))) return;
            AddBounds(x-radius,y-radius,x+radius,y+radius,key*0x85ebca6bu);
        }
        void AddCaster(float left, float bottom, float right, float top, uint32_t key, uint32_t refit)
        {
            // Include the same 6 m guard as the origin-only fallback.
            if (!(std::isfinite(left) && std::isfinite(bottom) && std::isfinite(right) && std::isfinite(top))) return;
            AddBounds(left-6.f,bottom-6.f,right+6.f,top+6.f,key^(refit*0x85ebca6bu));
        }
        // Match the terminal mesh NEE distance plus the source extent.
        void AddEmitter(float x, float y, float radius, uint32_t phase)
        {
            AddLight(x,y,16.f+radius,phase);
        }
        uint32_t Combine(const uint32_t (&coarse)[256], const IrradianceGrid* previous=nullptr)
        {
            uint32_t changed = 0;
            for (int y=0;y<Side;++y)
                for (int x=0;x<Side;++x)
                {
                    const int i=y*Side+x;
                    cells[i] = coarse[(y/4)*16+x/4] ^ (cells[i]*0x9e3779b9u);
                    if (previous && cells[i]!=previous->cells[i]) ++changed;
                }
            return changed;
        }
    };
    static_assert(sizeof(IrradianceGrid) == 16384);

    // Keep a key only for uninterrupted illumination. A car leaving a tile
    // must not resurrect a sparse entry from before it entered. Grid origins
    // move in 24 m steps, so overlapping cells have an exact integer offset.
    struct IrradianceHistory
    {
        IrradianceGrid keys[2]{};

        const IrradianceGrid& Update(uint32_t frame, const IrradianceGrid (&raw)[2],
            bool consecutive, float deltaX, float deltaY)
        {
            constexpr int side = IrradianceGrid::Side;
            const auto offset = [](float delta) {
                return std::isfinite(delta) ? int(std::clamp(delta/6.f,-float(side),float(side))) : side;
            };
            const int dx = offset(deltaX), dy = offset(deltaY);
            const unsigned now = frame&1u, old = now^1u;
            auto& out = keys[now];
            for (int y=0;y<side;++y)
                for (int x=0;x<side;++x)
                {
                    const int i=y*side+x;
                    const int j=(y+dy)*side+x+dx;
                    const bool overlap = consecutive && unsigned(x+dx)<side && unsigned(y+dy)<side;
                    const uint32_t key = raw[now].cells[i];
                    // Zero keeps changing light out of both persistent banks.
                    // On the first stable frame mint a fresh, nonzero key.
                    const uint32_t previous = overlap ? keys[old].cells[j] : 0u;
                    const uint32_t fresh = key^(frame*0x85ebca6bu);
                    if (overlap && raw[old].cells[j]!=key) out.cells[i]=0u;
                    else out.cells[i]=previous ? previous : (fresh ? fresh : 1u);
                }
            return out;
        }
    };
}
