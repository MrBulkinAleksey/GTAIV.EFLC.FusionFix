#pragma once

#include "writer.hpp"
#include <cmath>
#include <cstdio>
#include <stdexcept>
#include <string_view>
#include <vector>

// Little-endian, same scene ABI as the recorder. Only producer-owned data
// travels to disk. A camera-only record retains the previous mesh membership.
namespace RenderScene::Archive
{
    constexpr uint32_t MaxFrames = 600;

    // Remove vertical lens shift before deriving the projection scale.
    inline float VerticalFov(const float (&clip)[4][4])
    {
        float yy=0, yw=0, ww=0;
        for (int i=0;i<3;++i)
        {
            yy+=clip[1][i]*clip[1][i];
            yw+=clip[1][i]*clip[3][i];
            ww+=clip[3][i]*clip[3][i];
        }
        if (!(ww>0.f)) return 0.785398f;
        const float scale=(yy-yw*yw/ww)/ww;
        return std::isfinite(scale) && scale>0.f ? 2.f*std::atan(1.f/std::sqrt(scale)) : 0.785398f;
    }
    // A replay mask has its own bit domain, independent of the archive length.
    constexpr bool ParseMaskDigits(std::wstring_view text, uint32_t allowed, uint32_t& result)
    {
        if (text.empty()) return false;
        uint32_t value = 0;
        for (auto ch : text)
        {
            if (ch < L'0' || ch > L'9') return false;
            const auto digit = uint32_t(ch - L'0');
            if (value > (UINT32_MAX - digit) / 10u) return false;
            value = value * 10u + digit;
        }
        if (value & ~allowed) return false;
        result = value;
        return true;
    }

    constexpr bool ParseMask(const wchar_t* text, uint32_t allowed, uint32_t& result)
    {
        return text && ParseMaskDigits(text,allowed,result);
    }

    // MASK[:DOMAINS[:DEPTH[:RR2:RR3]]][+STUDY]. Commit only after validating every field.
    constexpr bool ParseSampling(std::wstring_view text, uint32_t allowedDomains, uint32_t& sampling,
        uint32_t& domains, CameraPathPolicy& policy)
    {
        uint32_t study = 0;
        const auto suffix=text.find(L'+');
        if (suffix!=text.npos)
        {
            if (!ParseMaskDigits(text.substr(suffix+1),CameraStudy::Allowed,study)) return false;
            text=text.substr(0,suffix);
        }
        uint32_t words[5] = {0,domains};
        unsigned count = 0;
        for (;;)
        {
            const auto split = text.find(L':');
            if (count == 5 || !ParseMaskDigits(text.substr(0,split),UINT32_MAX,words[count])) return false;
            ++count;
            if (split == text.npos) break;
            text.remove_prefix(split+1);
        }
        const CameraPathPolicy candidate{words[2],words[3],words[4],study};
        if (count == 4 || (words[0] & ~CameraSampling::Allowed) || (words[1] & ~allowedDomains) ||
            !candidate.Valid(words[0])) return false;
        sampling = words[0];
        domains = words[1];
        policy = candidate;
        return true;
    }

    constexpr uint64_t MaxBytes = 2ull << 30;
    struct Header
    {
        uint32_t magic = 0x43534646u; // FFSC
        uint32_t format = 8, protocol = Version, frameBytes = sizeof(FrameData);
        uint32_t instanceBytes = sizeof(Instance), count = 0;
    };
    struct Record
    {
        uint32_t width, height, index, changed;
        uint32_t instances, moving, geometry, textures;
        uint32_t motionOnly, disabled, skipped, checksum;
    };
    // Format 2 adds these lengths after Record. Billboards are per frame.
    // A nonzero horizon serial replaces the mesh, including an empty one.
    struct FrameExtras
    {
        uint32_t billboards, horizonSerial, vertices, indices;
    };
    static_assert(sizeof(Header) == 24 && sizeof(Record) == 48 && sizeof(FrameExtras) == 16);

    inline void Require(bool ok, const char* message)
    {
        if (!ok) throw std::runtime_error(message);
    }

    inline size_t InstanceBytes(const Record& h)
    {
        return (h.motionOnly ? h.moving : h.instances)*sizeof(Instance);
    }

    inline size_t Size(const Record& h, const FrameExtras* extra = nullptr)
    {
        Require(h.width && h.height && h.width <= 8192 && h.height <= 8192 &&
            uint64_t(h.width)*h.height <= 16777216, "invalid scene dimensions");
        Require(h.instances <= MaxInstances && h.moving <= h.instances && h.geometry <= GeometryCapacity &&
            h.textures <= TextureCapacity && h.motionOnly <= 1 && h.changed <= 1 &&
            (h.changed || !(h.instances || h.moving || h.geometry || h.textures || h.motionOnly)),
            "invalid scene record lengths");
        const size_t base = sizeof(Record)+sizeof(FrameData)+sizeof(EmissiveDraw)*MaxEmissiveDraws+
            InstanceBytes(h)+h.geometry+h.textures;
        if (!extra) return base;
        Require(extra->billboards <= MaxBillboards && extra->vertices <= MaxFarVertices &&
            extra->indices <= MaxFarIndices && extra->indices % 3 == 0 &&
            (!extra->indices || extra->vertices) && (!extra->horizonSerial || h.changed) &&
            (extra->horizonSerial || !(extra->vertices || extra->indices)), "invalid scene extras");
        return base + sizeof(FrameExtras) + extra->billboards*sizeof(Billboard) +
            extra->vertices*sizeof(FarVertex) + extra->indices*sizeof(uint32_t);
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

    inline std::vector<uint8_t> Encode(const Packet& p, uint32_t w, uint32_t h, uint32_t index, bool changed,
        uint32_t previousHorizon = 0)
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
        FrameExtras extra{p.BillboardCount,0,0,0};
        if (changed && p.FarHorizonSerial && p.FarHorizonSerial != previousHorizon)
        {
            extra.horizonSerial = p.FarHorizonSerial;
            extra.vertices = p.FarVertexCount;
            extra.indices = p.FarIndexCount;
        }
        std::vector<uint8_t> data(Size(r,&extra)+2*sizeof(WaterGrid));
        auto* dst = data.data();
        auto put = [&](const void* part, size_t bytes)
        {
            std::memcpy(dst,part,bytes);
            dst += bytes;
        };
        put(&r,sizeof(r));
        put(&extra,sizeof(extra));
        put(&p.Frame,sizeof(p.Frame));
        put(&p.WaterMap,sizeof(p.WaterMap));
        put(&p.NearWaterMap,sizeof(p.NearWaterMap));
        put(p.Emission,sizeof(p.Emission));
        put(p.Instances,InstanceBytes(r));
        put(p.GeometryData,r.geometry);
        put(p.TextureData,r.textures);
        put(p.Billboards,extra.billboards*sizeof(Billboard));
        put(p.FarVertices,extra.vertices*sizeof(FarVertex));
        put(p.FarIndices,extra.indices*sizeof(uint32_t));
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
            if (data.size() < sizeof(Record)+sizeof(FrameExtras) || data.size() > MaxBytes-bytes || Count() >= MaxFrames)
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
            f.BlasBudgetMiB >= MinBlasBudgetMiB && f.BlasBudgetMiB <= MaxBlasBudgetMiB &&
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
                (!(m.Flags & GeometryFlags::UnitUV) || ((m.Flags & GeometryFlags::HasUvs) && !(m.Flags & GeometryFlags::VertexUpdate))) &&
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

    // Formats 1..4 store exactly the frame prefix through PostFxScreen.
    // Pin it here so a future ABI change cannot silently shift archive reads.
    constexpr size_t LegacyFrameBytes = 41988;
    constexpr size_t MaterialFrameBytes = 42692; // formats 5 and 6
    static_assert(offsetof(FrameData, HeightFog) == MaterialFrameBytes);
    static_assert(offsetof(FrameData, Materials) == LegacyFrameBytes);
    static_assert(offsetof(FrameData, EmissionBandCount) == 376);

    // The host translates producer-specific fields in old frame prefixes.
    // Only the leading instances in the new record need conversion.
    using LegacyUpgrade = void (*)(Packet&, uint32_t updatedInstances);

    class Reader
    {
        std::FILE* file;
        uint32_t next = 0, count = 0;
        bool hasExtras = false, hasWater = false, hasDetail = false;
        uint32_t protocol = 0;
        size_t frameBytes = 0;
        LegacyUpgrade upgrade;
        uint64_t bytes = sizeof(Header);
        std::vector<uint8_t> data;
        void Read(void* dst, size_t length)
        {
            Require(std::fread(dst,1,length,file) == length,"truncated scene archive");
        }
    public:
        explicit Reader(std::FILE* input, LegacyUpgrade legacy = nullptr) : file(input), upgrade(legacy)
        {
            Header h, expected;
            Require(file != nullptr,"cannot open scene archive");
            Read(&h,sizeof(h));
            Require(h.magic == expected.magic &&
                (((h.format == 1 || h.format == 2) && h.protocol == 42) ||
                 (h.format == 3 && h.protocol == 43) ||
                 (h.format == 4 && (h.protocol == 44 || h.protocol == 45)) ||
                 (h.format == 5 && h.protocol == 46) ||
                 (h.format == 6 && h.protocol == 47) ||
                 (h.format == 7 && (h.protocol == 48 || h.protocol == 49 || h.protocol == 50)) ||
                 (h.format == expected.format && h.protocol == Version)) &&
                h.frameBytes == (h.format < 5 ? LegacyFrameBytes : h.format < 7 ? MaterialFrameBytes :
                    h.format == 7 ? offsetof(FrameData,Sampling) : sizeof(FrameData)) &&
                h.instanceBytes == sizeof(Instance) &&
                h.count && h.count <= MaxFrames,"incompatible or unfinished scene archive");
            Require(h.format >= 5 || upgrade, "legacy scene archive requires an adapter");
            frameBytes = h.frameBytes;
            count = h.count;
            protocol = h.protocol;
            hasExtras = h.format >= 2;
            hasWater = h.format >= 3;
            hasDetail = h.format >= 4;
        }
        uint32_t Count() const { return count; }
        uint32_t ProtocolVersion() const { return protocol; }
        Record Next(Packet& p)
        {
            Record r;
            Read(&r,sizeof(r));
            Require(next < count && r.index == next && (next || (r.changed && !r.motionOnly)),
                "scene stream does not start with a full packet");
            FrameExtras extra{};
            if (hasExtras) Read(&extra,sizeof(extra));
            constexpr size_t oldStride = offsetof(Billboard, Corners);
            const auto length = Size(r,hasExtras ? &extra : nullptr) - (sizeof(FrameData)-frameBytes)
                - (protocol < 47 ? extra.billboards*(sizeof(Billboard)-oldStride) : 0)
                + (hasWater + hasDetail)*sizeof(WaterGrid);
            const size_t prefix = sizeof(r) + (hasExtras ? sizeof(extra) : 0);
            bytes += length;
            Require(bytes <= MaxBytes,"oversized scene archive");
            data.resize(length);
            const auto checksum = r.checksum;
            r.checksum = 0;
            std::memcpy(data.data(),&r,sizeof(r));
            if (hasExtras) std::memcpy(data.data()+sizeof(r),&extra,sizeof(extra));
            Read(data.data()+prefix,length-prefix);
            Require(Checksum(data.data(),length)==checksum,"scene record checksum mismatch");
            auto* src = data.data()+prefix;
            auto take = [&](void* dest, size_t size)
            {
                std::memcpy(dest,src,size);
                src += size;
            };
            p.Signature = Magic;
            p.FrameSerial = ++next;
            p.RasterDisabled = r.disabled;
            if (frameBytes < sizeof(FrameData)) p.Frame = {};
            take(&p.Frame,frameBytes);
            if (hasWater)
            {
                take(&p.WaterMap,sizeof(p.WaterMap));
                Require(p.WaterMap.count <= 16,"invalid water level count");
            }
            else p.WaterMap = {};
            if (hasDetail)
            {
                take(&p.NearWaterMap,sizeof(p.NearWaterMap));
                Require(p.NearWaterMap.count <= 16,"invalid near water level count");
            }
            else p.NearWaterMap = {};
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
            p.BillboardCount = extra.billboards;
            if (protocol >= 47)
                take(p.Billboards,extra.billboards*sizeof(Billboard));
            else for (uint32_t i=0; i<extra.billboards; ++i)
            {
                p.Billboards[i] = {};
                take(&p.Billboards[i],oldStride);
            }
            for (uint32_t i=0; i<extra.billboards; ++i)
                Require(p.Billboards[i].TextureSlot <= MaxTextureSlots,"invalid billboard texture slot");
            if (!r.index || extra.horizonSerial)
            {
                p.FarHorizonSerial = extra.horizonSerial;
                p.FarVertexCount = extra.vertices;
                p.FarIndexCount = extra.indices;
                take(p.FarVertices,extra.vertices*sizeof(FarVertex));
                take(p.FarIndices,extra.indices*sizeof(uint32_t));
                for (uint32_t i=0; i<extra.indices; ++i)
                    Require(p.FarIndices[i] < extra.vertices,"invalid far horizon index");
            }
            Validate(p);
            if (frameBytes == LegacyFrameBytes)
                upgrade(p,r.motionOnly ? r.moving : r.instances);
            Require(p.Frame.EmissionBandCount <= MaxEmissionBands,"invalid emission band count");
            return r;
        }
    };
}
