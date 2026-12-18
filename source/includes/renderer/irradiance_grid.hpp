#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace RenderScene
{
    // One 6 m key per tile inside the 384 m light grid. The coarse grid
    // remains authoritative for direct shadows and path tracing. Only the
    // short-lived diffuse cache uses this finer moving-caster footprint.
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
}
