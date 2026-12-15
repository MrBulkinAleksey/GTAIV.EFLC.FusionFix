#pragma once

#include "scene.hpp"
#include <cstring>
#include <span>

namespace RenderScene
{
    using Bytes = std::span<const std::byte>;
    template<class Container> Bytes Raw(const Container& data)
    {
        return std::as_bytes(std::span(data.data(),data.size()));
    }

    struct MeshView
    {
        Bytes positions{}, indices{}, uv{}, colors{}, skin{}, palette{};
    };

    // Adapter-independent serializer. Failure leaves the stream unchanged.
    inline bool AppendGeometry(Packet& packet, size_t& cursor, const Geometry& mesh, MeshView src)
    {
        namespace F = GeometryFlags;
        const bool update = (mesh.Flags & F::VertexUpdate) != 0;
        const bool dynamic = (mesh.Flags & F::Dynamic) != 0;
        const bool deform = (mesh.Flags & F::Deform) != 0;
        const uint64_t size = sizeof(mesh)+GeometryPayload(mesh);
        if (cursor > GeometryCapacity || size > GeometryCapacity-cursor || !mesh.Vertices ||
            !mesh.Indices || mesh.Indices%3 || (deform && mesh.Reserved != 8) ||
            (dynamic ? (!mesh.Reserved || mesh.Reserved > 192) : (mesh.Reserved || update)) ||
            src.palette.size() != mesh.Reserved*48ull) return false;
        const uint64_t count = update ? 0 : mesh.Vertices;
        if (src.positions.size() != count*12 || src.indices.size() != (update ? 0 : mesh.Indices*4ull) ||
            src.uv.size() != ((mesh.Flags & F::HasUvs) ? count*4 : 0) ||
            src.colors.size() != ((mesh.Flags & F::HasColors) ? count*4 : 0) ||
            src.skin.size() != (dynamic && !deform ? count*8 : 0)) return false;

        auto* dst = packet.GeometryData+cursor;
        std::memcpy(dst,&mesh,sizeof(mesh));
        dst += sizeof(mesh);
        auto copy = [&](Bytes data)
        {
            if (!data.empty()) std::memcpy(dst,data.data(),data.size());
            dst += data.size();
        };
        copy(src.positions);
        copy(src.indices);
        copy(src.uv);
        copy(src.colors);
        if (deform && count)
        {
            std::memset(dst,0,size_t(count)*8);
            dst += size_t(count)*8;
        }
        else copy(src.skin);
        copy(src.palette);
        cursor += size_t(size);
        return true;
    }

    inline TextureTier TierForSlot(uint32_t slot)
    {
        return slot > TextureBase(TextureTier::Close) ? TextureTier::Close :
            slot > TextureBase(TextureTier::Detailed) ? TextureTier::Detailed :
            slot > TextureBase(TextureTier::Standard) ? TextureTier::Standard : TextureTier::Fallback;
    }

    inline bool ValidTexture(const TextureRecord& t, uint32_t budget)
    {
        const auto tier = TierForSlot(t.Slot);
        return t.Slot && t.Slot <= MaxTextureSlots && t.Width && t.Height &&
            t.Width <= TextureSide(tier) && t.Height <= TextureSide(tier) &&
            t.Slot-TextureBase(tier) <= TextureSlots(budget,tier);
    }

    inline bool AppendTexture(Packet& packet, const TextureRecord& t, Bytes rgba)
    {
        if (!ValidTexture(t,packet.Frame.BlasBudgetMiB) || rgba.size() != uint64_t(t.Width)*t.Height*4 ||
            packet.TextureBytes > TextureCapacity || sizeof(t)+rgba.size() > TextureCapacity-packet.TextureBytes)
            return false;
        auto* dst = packet.TextureData+packet.TextureBytes;
        std::memcpy(dst,&t,sizeof(t));
        std::memcpy(dst+sizeof(t),rgba.data(),rgba.size());
        packet.TextureBytes += uint32_t(sizeof(t)+rgba.size());
        return true;
    }
}
