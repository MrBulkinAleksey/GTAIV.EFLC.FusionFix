#pragma once

#include "scene.hpp"
#include "half.hpp"
#include "emission.hpp"
#include "view.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <span>

namespace RenderScene
{
    using Bytes = std::span<const std::byte>;
    template<class Container> Bytes Raw(const Container& data)
    {
        return std::as_bytes(std::span(data.data(),data.size()));
    }

    inline bool InUnitUV(float u, float v)
    {
        return u >= 0.f && u <= 1.f && v >= 0.f && v <= 1.f;
    }

    inline uint32_t PackUnitUV(float u, float v)
    {
        auto channel = [](float x) { return uint32_t(std::clamp(x,0.f,1.f)*65535.f + 0.5f); };
        return channel(u) | (channel(v)<<16);
    }

    inline float UnitUVChannel(uint32_t bits)
    {
        return float(bits & 65535u) * (1.f/65535.f);
    }

    inline uint32_t PackOctNormal(float x, float y, float z)
    {
        // Octahedral projection cancels the Euclidean length. Preserve
        // the degenerate-vector cutoff without normalizing twice.
        const float length2 = x*x + y*y + z*z;
        if (!std::isfinite(length2) || length2 <= 1e-16f)
            return 0x7fff7fffu;
        const float inv = 1.0f / (std::abs(x) + std::abs(y) + std::abs(z));
        float ox = x * inv;
        float oy = y * inv;
        if (z < 0.0f)
        {
            const float nx = (1.0f - std::abs(oy)) * (ox >= 0.0f ? 1.0f : -1.0f);
            const float ny = (1.0f - std::abs(ox)) * (oy >= 0.0f ? 1.0f : -1.0f);
            ox = nx;
            oy = ny;
        }
        const auto enc = [](float v) -> uint32_t
        {
            const float u = std::clamp(v * 0.5f + 0.5f, 0.0f, 1.0f);
            return static_cast<uint32_t>(std::lround(u * 65535.0f)) & 0xffffu;
        };
        return enc(ox) | (enc(oy) << 16);
    }

    struct MeshView
    {
        Bytes positions{}, indices{}, uv{}, colors{}, skin{}, palette{}, normals{};
    };

    inline bool ValidGeometry(const Geometry& mesh)
    {
        namespace F = GeometryFlags;
        const bool update = (mesh.Flags & F::VertexUpdate) != 0;
        if (!mesh.Vertices || !mesh.Indices || mesh.Indices%3 ||
            ((mesh.Flags & F::UnitUV) && (update || !(mesh.Flags & F::HasUvs))) ||
            (update && (mesh.Flags & F::HasNormals)) ||
            ((mesh.Flags & F::Deform) && mesh.Reserved != 8)) return false;
        return (mesh.Flags & F::Dynamic) ? mesh.Reserved && mesh.Reserved <= 192 : !mesh.Reserved && !update;
    }

    inline bool ValidTriangle(const Geometry& mesh, uint32_t a, uint32_t b, uint32_t c)
    {
        return a < mesh.Vertices && b < mesh.Vertices && c < mesh.Vertices;
    }

    // Validate the record boundary here. The consumer checks indices while
    // visiting triangles so live BLAS builds need no extra pass over geometry.
    inline bool ReadGeometry(const Packet& packet, size_t& pos, Geometry& mesh, const uint8_t*& data)
    {
        const size_t end = packet.GeometryBytes;
        if (end > GeometryCapacity || pos > end || end-pos < sizeof(Geometry)) return false;
        Geometry record;
        std::memcpy(&record,packet.GeometryData+pos,sizeof(record));
        const size_t offset = pos+sizeof(record);
        const uint64_t bytes = GeometryPayload(record);
        if (!ValidGeometry(record) || bytes > end-offset) return false;
        mesh = record;
        data = packet.GeometryData+offset;
        pos = offset+size_t(bytes);
        return true;
    }

    // Adapter-independent serializer. Failure leaves the stream unchanged.
    inline bool AppendGeometry(Packet& packet, size_t& cursor, const Geometry& mesh, MeshView src)
    {
        namespace F = GeometryFlags;
        const bool update = (mesh.Flags & F::VertexUpdate) != 0;
        const bool dynamic = (mesh.Flags & F::Dynamic) != 0;
        const bool deform = (mesh.Flags & F::Deform) != 0;
        const uint64_t size = sizeof(mesh)+GeometryPayload(mesh);
        if (cursor > GeometryCapacity || size > GeometryCapacity-cursor || !ValidGeometry(mesh) ||
            src.palette.size() != mesh.Reserved*48ull) return false;
        const uint64_t count = update ? 0 : mesh.Vertices;
        if (src.positions.size() != count*12 || src.indices.size() != (update ? 0 : mesh.Indices*4ull) ||
            src.uv.size() != ((mesh.Flags & F::HasUvs) ? count*4 : 0) ||
            src.colors.size() != ((mesh.Flags & F::HasColors) ? count*4 : 0) ||
            src.normals.size() != ((mesh.Flags & F::HasNormals) ? count*4 : 0) ||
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
        copy(src.normals);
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

    // The smallest decoded tier that preserves the source dimensions, capped
    // at Close. A slot at this tier satisfies every subsequent detail request.
    constexpr uint32_t HighestUsefulTier(uint32_t width, uint32_t height)
    {
        uint32_t level = TextureTierCount - 1;
        const auto side = (std::max)(width, height);
        while (level && side <= TextureSide(TextureTier(level - 1))) --level;
        return level;
    }

    constexpr uint32_t CachedTextureDetail(uint32_t level, uint32_t highest)
    {
        return level >= highest ? TextureTierCount - 1 : level;
    }

    constexpr uint32_t CompressedTextureSide(TextureTier tier)
    {
        return tier == TextureTier::Close || tier == TextureTier::Detailed ? 2048u : 1024u;
    }

    inline bool ValidTexture(const TextureRecord& t, uint32_t budget)
    {
        const auto tier = TierForSlot(t.Slot);
        const uint32_t fmt = t.Flags & TextureFlags::FormatMask;
        if (fmt)
        {
            const uint32_t mips = (t.Flags & TextureFlags::MipMask) >> TextureFlags::MipShift;
            const uint32_t maxDim = CompressedTextureSide(tier);
            return t.Slot && t.Slot <= MaxTextureSlots &&
                t.Slot - TextureBase(tier) <= TextureSlots(budget, tier) &&
                t.Width >= 4u && t.Height >= 4u && t.Width <= maxDim && t.Height <= maxDim &&
                (t.Width & 3u) == 0u && (t.Height & 3u) == 0u &&
                (fmt == TextureFlags::Bc1 || fmt == TextureFlags::Bc2 || fmt == TextureFlags::Bc3) &&
                mips <= MaxTextureMips;
        }
        return t.Slot && t.Slot <= MaxTextureSlots && t.Width && t.Height &&
            t.Width <= TextureSide(tier) && t.Height <= TextureSide(tier) &&
            t.Slot-TextureBase(tier) <= TextureSlots(budget,tier);
    }

    struct TextureUpload
    {
        TextureRecord record;
        uint32_t offset, bytes;
    };

    // Texture records are tightly packed. Advance only after both the header
    // and its entire mip chain have been validated.
    inline bool ReadTexture(const Packet& packet, uint32_t budget, size_t& pos, TextureUpload& upload)
    {
        const size_t end = packet.TextureBytes;
        if (end > TextureCapacity || pos > end || end-pos < sizeof(TextureRecord)) return false;
        TextureRecord t;
        std::memcpy(&t,packet.TextureData+pos,sizeof(t));
        if (!ValidTexture(t,budget)) return false;
        const size_t offset = pos+sizeof(t);
        const uint64_t bytes = TexturePayloadBytes(t);
        if (bytes > end-offset) return false;
        upload = {t,uint32_t(offset),uint32_t(bytes)};
        pos = offset+size_t(bytes);
        return true;
    }

    inline bool AppendTexture(Packet& packet, const TextureRecord& t, Bytes rgba)
    {
        if (!ValidTexture(t,packet.Frame.BlasBudgetMiB) || rgba.size() != TexturePayloadBytes(t) ||
            packet.TextureBytes > TextureCapacity || sizeof(t)+rgba.size() > TextureCapacity-packet.TextureBytes)
            return false;
        auto* dst = packet.TextureData+packet.TextureBytes;
        std::memcpy(dst,&t,sizeof(t));
        std::memcpy(dst+sizeof(t),rgba.data(),rgba.size());
        packet.TextureBytes += uint32_t(sizeof(t)+rgba.size());
        return true;
    }

    // One writer per frame, on the same heap-allocated Packet for the
    // duration of a session. The consumer owns the acknowledgement fields.
    class Writer
    {
        Packet& packet;
        uint32_t meshes = 0;

        static bool ValidTransform(const float (&matrix)[3][4])
        {
            for (const auto& row : matrix)
                for (float v : row) if (!std::isfinite(v)) return false;
            return true;
        }
    public:
        explicit Writer(Packet& p) : packet(p) {}
        Writer(const Writer&) = delete;
        Writer& operator=(const Writer&) = delete;

        FrameData& Begin(uint32_t epoch, uint32_t index)
        {
            packet.Signature = Magic;
            packet.InstanceCount = packet.DynamicCount = packet.MotionOnly = 0;
            packet.GeometryBytes = packet.TextureBytes = packet.SkippedByBudget = 0;
            packet.RecordFrames = meshes = 0;
            packet.RasterDisabled = 0;
            packet.BillboardCount = 0;
            packet.WaterMap = {};
            packet.NearWaterMap = {};
            packet.FarHorizonSerial = packet.FarVertexCount = packet.FarIndexCount = 0;
            std::memset(packet.Emission,0,sizeof(packet.Emission));
            auto& f = packet.Frame;
            f = {};
            f.SceneEpoch = epoch;
            f.FrameIndex = index;
            f.BlasBudgetMiB = DefaultBlasBudgetMiB;
            f.MaxRayDistance = 100.f;
            f.AmbientScale = 1.f;
            f.SunDirection[2] = 1.f;
            return f;
        }

        // Retain the acknowledged scene and all its slot assignments. A delta
        // may carry texture bytes and pose refits together. Refresh the camera,
        // lights and transient effects before publishing the next frame.
        FrameData* BeginUpdate(uint32_t index)
        {
            if (packet.Signature != Magic || !packet.FrameSerial || packet.Serial != packet.SeenSerial ||
                packet.Result != Status::Ready || packet.InstanceCount > MaxInstances ||
                packet.DynamicCount > packet.InstanceCount) return nullptr;
            packet.MotionOnly = 1;
            packet.GeometryBytes = packet.TextureBytes = packet.BillboardCount = meshes = 0;
            packet.Frame.FrameIndex = index;
            packet.Frame.LightCount = 0;
            return &packet.Frame;
        }

        bool Mesh(const Geometry& mesh, MeshView src)
        {
            const bool upload = !(mesh.Flags & GeometryFlags::VertexUpdate);
            if (packet.MotionOnly && upload) return false;
            size_t cursor = packet.GeometryBytes;
            if ((upload && meshes >= MaxNewMeshes) || !AppendGeometry(packet,cursor,mesh,src)) return false;
            packet.GeometryBytes = uint32_t(cursor);
            if (upload) ++meshes;
            return true;
        }

        bool Texture(const TextureRecord& t, Bytes rgba) { return AppendTexture(packet,t,rgba); }

        bool Place(const Instance& item, bool moving)
        {
            if (packet.MotionOnly || packet.InstanceCount >= MaxInstances || (moving && packet.InstanceCount != packet.DynamicCount) ||
                item.DiffuseTextureSlot > MaxTextureSlots || !ValidTransform(item.Transform))
                return false;
            packet.Instances[packet.InstanceCount++] = item;
            if (moving) ++packet.DynamicCount;
            return true;
        }

        // A delta cannot change bindings or redirect motion to a different object.
        bool UpdateTransform(uint32_t index, uint64_t mesh, uint32_t owner, const float (&matrix)[3][4])
        {
            if (!packet.MotionOnly || index >= packet.DynamicCount || index >= MaxInstances || !ValidTransform(matrix))
                return false;
            auto& item = packet.Instances[index];
            if (item.Id != mesh || item.Owner != owner) return false;
            std::memmove(item.Transform,matrix,sizeof(item.Transform));
            return true;
        }

        bool SetEmission(uint32_t row, const EmissionControl::Gains& gains, float fallback = 1.f)
        {
            return EmissionControl::Set(packet.Frame,row,gains,fallback);
        }

        void ClearSprites() { ReflectionSprites::Clear(packet.Frame); }

        bool ReflectedSprite(const Sprite& sprite, float halfWidth = 0.f, float halfHeight = 0.f, float pull = 0.f)
        {
            return ReflectionSprites::Add(packet.Frame,sprite,halfWidth,halfHeight,pull);
        }

        bool DistantSprite(const Sprite& sprite) { return ReflectionSprites::AddDistant(packet.Frame,sprite); }

        bool Effect(const Billboard& effect)
        {
            if (packet.BillboardCount >= MaxBillboards || effect.TextureSlot > MaxTextureSlots ||
                (!(effect.Flags & BillboardFlags::MeshFace) && !(effect.Radius > 0.f)) || !std::isfinite(effect.Radius) || !std::isfinite(effect.Opacity) ||
                !std::isfinite(effect.Rotation)) return false;
            for (float v : effect.Position) if (!std::isfinite(v)) return false;
            for (float v : effect.Color) if (!std::isfinite(v)) return false;
            if (effect.Flags & BillboardFlags::MeshInstance)
            {
                const auto start = effect.Colors[0], n = effect.Colors[1];
                if (!n || n > 64 || n > packet.BillboardCount || start > packet.BillboardCount-n) return false;
                for (uint32_t j=0; j<n; ++j)
                    if (!(packet.Billboards[start+j].Flags & BillboardFlags::MeshFace)) return false;
            }
            if (effect.Flags & (BillboardFlags::Triangle | BillboardFlags::MeshFace | BillboardFlags::MeshInstance))
            {
                for (const auto& corner : effect.Corners)
                {
                    for (float v : corner.Offset) if (!std::isfinite(v)) return false;
                    if (!FiniteHalf2(corner.UV)) return false;
                }
            }
            else for (unsigned i=0; i<2; ++i)
                if (!std::isfinite(effect.Size[i]) || !std::isfinite(effect.UvMin[i]) || !std::isfinite(effect.UvMax[i]))
                    return false;
            packet.Billboards[packet.BillboardCount++] = effect;
            return true;
        }

        bool Illuminate(const Light& light)
        {
            auto& f = packet.Frame;
            if (f.LightCount >= MaxLights || !(light.InverseRadius > 0.f) || !std::isfinite(light.InverseRadius) ||
                !std::isfinite(light.OuterCos) || !std::isfinite(light.InnerCos) || !std::isfinite(light.HalfSpacing)) return false;
            for (float v : light.Position) if (!std::isfinite(v)) return false;
            for (float v : light.Direction) if (!std::isfinite(v)) return false;
            for (float v : light.Color) if (!std::isfinite(v)) return false;
            for (float v : light.Pad) if (!std::isfinite(v)) return false;
            f.Lights[f.LightCount++] = light;
            return true;
        }

        bool Publish(uint32_t view, bool history)
        {
            auto& f = packet.Frame;
            if (!(f.NearClip > 0.f && f.FarClip > f.NearClip) ||
                f.BlasBudgetMiB < MinBlasBudgetMiB || f.BlasBudgetMiB > MaxBlasBudgetMiB ||
                view >= ReflectionViewCount) return false;
            f.Fx.Debug = view;
            f.Flags |= ReflectionFlags::Enabled;
            if (history) f.Flags |= ReflectionFlags::HistoryValid;
            else f.Flags &= ~ReflectionFlags::HistoryValid;
            ++packet.FrameSerial;
            ++packet.Serial;
            return true;
        }
    };
}
