#pragma once

#include "renderer/scene.hpp"

namespace RayTracingSceneProtocol
{
    // CE appends to one dot buffer around the whole board. Segments with
    // zero columns jump past the capture hook (0xC85753 -> 0xC8594E).
    struct TickerCursor
    {
        uintptr_t board = 0;
        uint32_t nextRun = 0, previousCount = 0;

        uint32_t Advance(uintptr_t source, uint32_t run, uint32_t count) noexcept
        {
            const bool continuing = source == board && run >= nextRun && count >= previousCount;
            const auto first = continuing ? previousCount : 0u;
            board = source;
            nextRun = run + 1;
            previousCount = count;
            return first;
        }
    };

    // The column and row alone cannot distinguish parallel sides of a
    // marquee. Also require the dot to lie within half a step of this line.
    inline bool StoreTickerDot(const RenderScene::TickerRun& run, const float (&dot)[3],
        uint8_t (&masks)[RenderScene::MaxTickerColumns]) noexcept
    {
        const float dx = run.Step[0], dy = run.Step[1];
        const float x = dot[0] - run.Origin[0], y = dot[1] - run.Origin[1];
        const float len2 = dx*dx + dy*dy;
        const float cross = x*dy - y*dx;
        if (!(cross > -0.5f*len2 && cross < 0.5f*len2)) return false;
        const float u = (x*dx + y*dy) / len2;
        if (!(u > -0.5f && u < float(run.Range >> 16) - 0.5f)) return false;
        const auto col = uint32_t(u + 0.5f);
        const auto index = (run.Range & 0xffffu) + col;
        if (index >= RenderScene::MaxTickerColumns) return false;
        const float v = (run.Origin[2] + col*run.Step[2] - dot[2]) / run.RowPitch;
        if (!(v > -0.5f && v < 4.5f)) return false;
        const auto bit = uint8_t(1u << uint32_t(v + 0.5f));
        if (masks[index] & bit) return false;
        masks[index] |= bit;
        return true;
    }
}
