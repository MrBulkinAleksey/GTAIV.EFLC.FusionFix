#pragma once

#include "renderer/scene.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace RenderScene
{
    // Sort compact keys once per view, before writing the upload heap.
    // Every tile can then retain its entire 64 x 32 bit visibility mask.
    template<class Resident>
    uint32_t CopyCameraEffects(void* dest, const Packet& packet, Resident resident)
    {
        static_assert(MaxBillboards == 64u*32u);
        const auto count = (std::min)(packet.BillboardCount,MaxBillboards);
        if (!count) return 0;
        struct Key { float depth; uint32_t index; };
        std::array<Key,MaxBillboards> order;
        const auto& camera = packet.Frame;
        const float* axis = camera.WorldToClip[3];
        if (axis[0] == 0.f && axis[1] == 0.f && axis[2] == 0.f) axis = camera.WorldToClip[2];
        uint32_t visible = 0;
        for (uint32_t i=0; i<count; ++i)
        {
            const auto& b = packet.Billboards[i];
            if ((b.Flags & BillboardFlags::RequireTexture) && (!b.TextureSlot || !resident(b.TextureSlot))) continue;
            float depth = 0.f;
            for (int k=0; k<3; ++k) depth += axis[k]*(b.Position[k]-camera.EyePosition[k]);
            if (std::isfinite(depth) && b.Radius > 0.f) order[visible++] = {depth,i};
        }
        std::sort(order.begin(),order.begin()+visible,[](Key a, Key b)
        {
            return a.depth == b.depth ? a.index < b.index : a.depth < b.depth;
        });
        auto* bytes = static_cast<uint8_t*>(dest);
        for (uint32_t i=0; i<visible; ++i)
            std::memcpy(bytes+i*sizeof(Billboard),&packet.Billboards[order[i].index],sizeof(Billboard));
        return visible;
    }
}
