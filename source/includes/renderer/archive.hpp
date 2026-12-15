#pragma once

#include "writer.hpp"
#include <cmath>
#include <cstdio>
#include <stdexcept>
#include <vector>

// Little-endian, same scene ABI as the recorder. Only producer-owned data
// travels to disk. A camera-only record retains the previous mesh membership.
namespace RenderScene::Archive
{
    constexpr uint32_t MaxFrames = 600;
    constexpr uint64_t MaxBytes = 2ull << 30;
    struct Header
    {
        uint32_t magic = 0x43534646u; // FFSC
        uint32_t format = 1, protocol = Version, frameBytes = sizeof(FrameData);
        uint32_t instanceBytes = sizeof(Instance), count = 0;
    };
    struct Record
    {
        uint32_t width, height, index, changed;
        uint32_t instances, moving, geometry, textures;
        uint32_t motionOnly, disabled, skipped, checksum;
    };
    static_assert(sizeof(Header) == 24 && sizeof(Record) == 48);

    inline void Require(bool ok, const char* message)
    {
        if (!ok) throw std::runtime_error(message);
    }

    inline size_t InstanceBytes(const Record& h)
    {
        return (h.motionOnly ? h.moving : h.instances)*sizeof(Instance);
    }

    inline size_t Size(const Record& h)
    {
        Require(h.width && h.height && h.width <= 8192 && h.height <= 8192 &&
            uint64_t(h.width)*h.height <= 16777216, "invalid scene dimensions");
        Require(h.instances <= MaxInstances && h.moving <= h.instances && h.geometry <= GeometryCapacity &&
            h.textures <= TextureCapacity && h.motionOnly <= 1 && h.changed <= 1 &&
            (h.changed || !(h.instances || h.moving || h.geometry || h.textures || h.motionOnly)),
            "invalid scene record lengths");
        return sizeof(Record)+sizeof(FrameData)+sizeof(EmissiveDraw)*MaxEmissiveDraws+
            InstanceBytes(h)+h.geometry+h.textures;
    }

    // Accidental corruption check. Archives are local, trusted debugging inputs.
    inline uint32_t Checksum(const uint8_t* src, size_t size)
    {
        uint32_t hash = 2166136261u;
        while (size >= 4)
        {
            uint32_t word;
            std::memcpy(&word,src,4);
            hash = (hash^word)*16777619u;
            src += 4;
            size -= 4;
        }
        while (size--) hash = (hash^*src++)*16777619u;
        return hash;
    }

    inline std::vector<uint8_t> Encode(const Packet& p, uint32_t w, uint32_t h, uint32_t index, bool changed)
    {
        Record r{w,h,index,uint32_t(changed)};
        r.disabled = p.RasterDisabled;
        if (changed)
        {
            r.instances = p.InstanceCount;
            r.moving = p.DynamicCount;
            r.geometry = p.GeometryBytes;
            r.textures = p.TextureBytes;
            r.motionOnly = p.MotionOnly;
            r.skipped = p.SkippedByBudget;
        }
        std::vector<uint8_t> data(Size(r));
        auto* dst = data.data();
        auto put = [&](const void* part, size_t bytes)
        {
            std::memcpy(dst,part,bytes);
            dst += bytes;
        };
        put(&r,sizeof(r));
        put(&p.Frame,sizeof(p.Frame));
        put(p.Emission,sizeof(p.Emission));
        put(p.Instances,InstanceBytes(r));
        put(p.GeometryData,r.geometry);
        put(p.TextureData,r.textures);
        return data;
    }

    // The caller owns the seekable binary file. A zero frame count marks an
    // unfinished stream until Finish succeeds. Live captures hash on the IO thread.
    class Output
    {
        std::FILE* file;
        Header header{};
        uint64_t bytes = sizeof(Header);
    public:
        explicit Output(std::FILE* dest) : file(dest) {}
        Output(const Output&) = delete;
        Output& operator=(const Output&) = delete;
        uint32_t Count() const { return header.count; }
        bool Begin() { return file && std::fwrite(&header,sizeof(header),1,file)==1; }

        bool Append(std::vector<uint8_t>& data)
        {
            if (data.size() < sizeof(Record) || data.size() > MaxBytes-bytes || Count() >= MaxFrames)
                return false;
            Record r;
            std::memcpy(&r,data.data(),sizeof(r));
            if (r.index != Count() || (!Count() && (!r.changed || r.motionOnly))) return false;
            r.checksum = 0;
            std::memcpy(data.data(),&r,sizeof(r));
            r.checksum = Checksum(data.data(),data.size());
            std::memcpy(data.data(),&r,sizeof(r));
            if (std::fwrite(data.data(),1,data.size(),file)!=data.size()) return false;
            bytes += data.size();
            ++header.count;
            return true;
        }

        bool Finish()
        {
            return Count() && std::fseek(file,0,SEEK_SET)==0 &&
                std::fwrite(&header,sizeof(header),1,file)==1;
        }
    };

    inline void Validate(const Packet& p)
    {
        Require(p.InstanceCount <= MaxInstances && p.DynamicCount <= p.InstanceCount &&
            p.GeometryBytes <= GeometryCapacity && p.TextureBytes <= TextureCapacity,"invalid scene counts");
        const auto& f = p.Frame;
        Require(f.LightCount <= MaxLights && f.Tickers.Count <= MaxTickerRuns && f.Tickers.Columns <= MaxTickerColumns &&
            f.Fx.Areas <= 8 && f.Fx.Distant <= 128 && f.Fx.Particles <= 64 &&
            f.BlasBudgetMiB >= MinBlasBudgetMiB && f.BlasBudgetMiB <= DefaultBlasBudgetMiB &&
            f.NearClip > 0 && f.FarClip > f.NearClip && std::isfinite(f.FarClip), "invalid scene frame");
        for (uint32_t i=0; i<f.Tickers.Count; ++i)
        {
            auto range = f.Tickers.Runs[i].Range;
            Require((range & 65535u)+(range>>16) <= MaxTickerColumns,"invalid ticker span");
        }
        for (size_t offset=0; offset<p.GeometryBytes;)
        {
            Geometry m;
            Require(sizeof(m) <= p.GeometryBytes-offset,"incomplete geometry header");
            std::memcpy(&m,p.GeometryData+offset,sizeof(m));
            offset += sizeof(m);
            const auto payload = GeometryPayload(m);
            Require(payload <= p.GeometryBytes-offset && m.Vertices && m.Indices && m.Indices%3 == 0 &&
                !((m.Flags & GeometryFlags::HasNormals) && (m.Flags & GeometryFlags::VertexUpdate)) &&
                m.Reserved <= 192,"invalid geometry record");
            if (!(m.Flags & GeometryFlags::VertexUpdate))
                for (uint32_t j=0; j<m.Indices; ++j)
                {
                    uint32_t vertex;
                    std::memcpy(&vertex,p.GeometryData+offset+12ull*m.Vertices+4ull*j,4);
                    Require(vertex < m.Vertices,"invalid triangle index");
                }
            offset += size_t(payload);
        }
        for (size_t offset=0; offset<p.TextureBytes;)
        {
            TextureRecord t;
            Require(sizeof(t) <= p.TextureBytes-offset,"incomplete texture header");
            std::memcpy(&t,p.TextureData+offset,sizeof(t));
            offset += sizeof(t);
            const uint64_t payload = TexturePayloadBytes(t);
            Require(ValidTexture(t,f.BlasBudgetMiB) && payload <= p.TextureBytes-offset,
                "invalid texture record");
            offset += size_t(payload);
        }
    }

    class Reader
    {
        std::FILE* file;
        uint32_t next = 0, count = 0;
        uint64_t bytes = sizeof(Header);
        std::vector<uint8_t> data;
        void Read(void* dst, size_t length)
        {
            Require(std::fread(dst,1,length,file) == length,"truncated scene archive");
        }
    public:
        explicit Reader(std::FILE* input) : file(input)
        {
            Header h, expected;
            Require(file != nullptr,"cannot open scene archive");
            Read(&h,sizeof(h));
            Require(h.magic == expected.magic && h.format == expected.format &&
                // Version 40 adds an optional geometry stream. Old packets omit it.
                (h.protocol == Version || (Version == 40 && h.protocol == 39)) &&
                h.frameBytes == sizeof(FrameData) && h.instanceBytes == sizeof(Instance) &&
                h.count && h.count <= MaxFrames,"incompatible or unfinished scene archive");
            count = h.count;
        }
        uint32_t Count() const { return count; }
        Record Next(Packet& p)
        {
            Record r;
            Read(&r,sizeof(r));
            Require(next < count && r.index == next && (next || (r.changed && !r.motionOnly)),
                "scene stream does not start with a full packet");
            const auto length = Size(r);
            bytes += length;
            Require(bytes <= MaxBytes,"oversized scene archive");
            data.resize(length);
            const auto checksum = r.checksum;
            r.checksum = 0;
            std::memcpy(data.data(),&r,sizeof(r));
            Read(data.data()+sizeof(r),length-sizeof(r));
            Require(Checksum(data.data(),length)==checksum,"scene record checksum mismatch");
            auto* src = data.data()+sizeof(r);
            auto take = [&](void* dest, size_t size)
            {
                std::memcpy(dest,src,size);
                src += size;
            };
            p.Signature = Magic;
            p.FrameSerial = ++next;
            p.RasterDisabled = r.disabled;
            take(&p.Frame,sizeof(p.Frame));
            take(p.Emission,sizeof(p.Emission));
            p.GeometryBytes = r.geometry;
            p.TextureBytes = r.textures;
            if (r.changed)
            {
                Require(!r.motionOnly || (p.InstanceCount == r.instances && p.DynamicCount == r.moving),
                    "motion packet changed scene membership");
                p.InstanceCount = r.instances;
                p.DynamicCount = r.moving;
                p.MotionOnly = r.motionOnly;
                p.SkippedByBudget = r.skipped;
                take(p.Instances,InstanceBytes(r));
                take(p.GeometryData,r.geometry);
                take(p.TextureData,r.textures);
                ++p.Serial;
            }
            Validate(p);
            return r;
        }
    };
}
