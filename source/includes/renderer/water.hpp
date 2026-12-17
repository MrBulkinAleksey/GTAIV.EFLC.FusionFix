#pragma once
#include "scene.hpp"
#include <algorithm>
#include <array>
#include <cmath>

namespace RenderScene
{
    // One cache per grid and scene. The adapter supplies a world-space height query.
    class WaterSampler
    {
        struct Cell { int x, y; float height; uint64_t updated; };
        Cell cells[4096]{};
    public:
        template<class Query>
        void Update(const float* centre, WaterGrid& grid, uint64_t now, float spacing, unsigned budget, Query query)
        {
            grid = {};
            static const auto order = []
            {
                std::array<int,4096> indices{};
                for (int i=0;i<4096;++i) indices[i] = i;
                auto distance = [](int i)
                {
                    const int x = i%64-32, y = i/64-32;
                    return x*x+y*y;
                };
                std::sort(indices.begin(),indices.end(),[&](int a, int b){ return distance(a)<distance(b); });
                return indices;
            }();
            grid.x = int(std::floor(centre[0]/spacing))-32;
            grid.y = int(std::floor(centre[1]/spacing))-32;
            grid.count = 1;
            grid.heights[0] = 0.f;
            for (int i : order)
            {
                const int x = grid.x+i%64, y = grid.y+i/64;
                auto& cell = cells[(x&63)+64*(y&63)];
                const bool known = cell.updated && cell.x == x && cell.y == y;
                if (budget && (!known || now-cell.updated >= 12000))
                {
                    --budget;
                    float z = 0.f;
                    const bool wet = query((x+0.5f)*spacing,(y+0.5f)*spacing,z)
                        && std::isfinite(z) && std::abs(z)<1000.f;
                    cell = {x,y,wet ? z : -65504.f,now};
                }
                else if (!known) continue;
                if (cell.height == -65504.f)
                {
                    grid.cells[i] = 255;
                    continue;
                }
                uint32_t level = 0;
                while (level < grid.count && std::abs(grid.heights[level]-cell.height)>0.08f) ++level;
                if (level >= 16) continue;
                if (level == grid.count) grid.heights[grid.count++] = cell.height;
                grid.cells[i] = static_cast<uint8_t>(level+1);
            }
        }
    };
}
