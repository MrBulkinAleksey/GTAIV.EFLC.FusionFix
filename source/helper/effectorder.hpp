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
        uint32_t visible = 0, faces = 0;
        std::array<uint32_t,MaxBillboards> firstFace{};
        for (uint32_t i=0; i<count; ++i)
        {
            const auto& b = packet.Billboards[i];
            if (b.Flags & BillboardFlags::MeshFace)
            {
                firstFace[i] = faces++;
                continue;
            }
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
        if (!visible) return 0;
        for (uint32_t i=0; i<visible; ++i)
        {
            auto b = packet.Billboards[order[i].index];
            if (b.Flags & BillboardFlags::MeshInstance)
            {
                const auto start = b.Colors[0], n = b.Colors[1];
                bool valid = start < count && n && n <= 64 && n <= count-start;
                for (uint32_t j=0; valid && j<n; ++j)
                    valid = (packet.Billboards[start+j].Flags & BillboardFlags::MeshFace) != 0;
                if (valid) b.Colors[0] = visible + firstFace[start];
                else b.Flags = BillboardFlags::MeshFace; // excluded from tile masks
            }
            std::memcpy(bytes+i*sizeof(Billboard),&b,sizeof(b));
        }
        if (faces)
            for (uint32_t i=0; i<count; ++i)
                if (packet.Billboards[i].Flags & BillboardFlags::MeshFace)
                    std::memcpy(bytes+(visible+firstFace[i])*sizeof(Billboard),&packet.Billboards[i],sizeof(Billboard));
        return visible+faces;
    }
}
