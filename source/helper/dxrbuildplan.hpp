#pragma once

#include "renderer/scene.hpp"
#include "dxr_instance_index.hpp"
#include "dxrinstance.hlsli"
#include <algorithm>
#include <array>
#include <type_traits>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <memory>
#include <new>
#include <vector>
#include <utility>

// CPU decisions shared by the live and offline DXR scene builders.
namespace DxrScene
{
    // During an epoch change the new scene can grow while the driver is
    // freeing the old one. Leave extra room for scratch and upload bursts.
    constexpr bool CanDeferSceneRelease(uint64_t headroom, uint64_t sceneBytes, bool busy)
    {
        constexpr uint64_t reserve = 256ull << 20;
        return !busy && sceneBytes && headroom >= reserve && headroom - reserve >= sceneBytes;
    }

    // A large eviction can spend several milliseconds per dozen driver
    // releases. Small batches stay inline unless retained by the mesh pool.
    struct RetiredBatch
    {
        static constexpr uint32_t MinAsyncCount = 16;
        uint32_t count = 0, unknown = 0;
        uint64_t bytes = 0;

        template<class Resources>
        static RetiredBatch Completed(const Resources& retired, uint64_t completed)
        {
            RetiredBatch batch;
            for (const auto& entry : retired)
            {
                if (entry.readyFence > completed) break;
                ++batch.count;
                if (entry.bytes == UINT64_MAX) ++batch.unknown;
                else batch.bytes += entry.bytes;
            }
            return batch;
        }

        bool CanDefer(uint64_t headroom, bool busy) const
        {
            return count >= MinAsyncCount && !unknown && CanDeferSceneRelease(headroom,bytes,busy);
        }
    };

    // One device, one indexed triangle list, fixed vertex/index formats,
    // stride and address presence. Other layouts must query the driver.
    template<class Info, size_t Capacity = 1024>
    class IndexedBlasSizes
    {
        static_assert(std::has_single_bit(Capacity));
        struct Entry { uint64_t counts, flags; Info info; };
        std::vector<Entry> entries = std::vector<Entry>(Capacity);

    public:
        uint32_t hits = 0, queries = 0;

        template<class Query>
        Info Get(uint32_t vertices, uint32_t indices, uint32_t geometryFlags, uint32_t buildFlags, Query query)
        {
            const auto counts = (uint64_t(vertices) << 32) | indices;
            const auto flags = (uint64_t(geometryFlags) << 32) | buildFlags;
            auto& entry = entries[InstanceIndex::Hash(counts,flags) & (Capacity - 1)];
            if (entry.counts == counts && entry.flags == flags && entry.info.ResultDataMaxSizeInBytes)
            {
                ++hits;
                return entry.info;
            }
            ++queries;
            const auto info = query();
            if (info.ResultDataMaxSizeInBytes && info.ScratchDataSizeInBytes)
                entry = {counts,flags,info};
            return info;
        }
    };

    // Pack immutable results from one submission into disjoint ranges.
    // No range is ever recycled, even when one member is evicted early.
    struct StaticBlasPages
    {
        static constexpr uint32_t Bytes = RenderScene::BlasAlignment;
        static constexpr uint32_t Alignment = 256;
        static_assert(Bytes % Alignment == 0);
        struct Range { uint32_t page, offset; };
        uint32_t used[RenderScene::MaxNewMeshes]{};
        uint32_t count = 0;

        std::optional<Range> Reserve(uint64_t bytes)
        {
            if (!bytes || bytes > Bytes) return {};
            const auto span = (uint32_t(bytes) + Alignment - 1) & ~(Alignment - 1);
            uint32_t page = 0;
            while (page < count && Bytes - used[page] < span) ++page;
            if (page == RenderScene::MaxNewMeshes) return {};
            if (page == count) ++count;
            const Range range{page,used[page]};
            used[page] += span;
            return range;
        }
    };

    // A scratch range is live until a UAV barrier or the end of the batch.
    // Replacing the buffer starts a fresh arena. The old one stays in staging.
    struct BlasScratch
    {
        uint64_t cursor = 0;
        struct Slice { uint64_t offset; bool barrier; };
        Slice Reserve(uint64_t bytes, uint64_t capacity)
        {
            constexpr uint64_t mask = StaticBlasPages::Alignment - 1;
            const auto aligned = (cursor + mask) & ~mask;
            const bool wrap = aligned > capacity || bytes > capacity - aligned;
            const auto at = wrap ? 0 : aligned;
            cursor = at + bytes;
            return {at,wrap};
        }
    };

    // Only private, fence-complete dynamic resources can enter these bins.
    // Separate UAV, bind-data and acceleration-structure resources even at
    // identical sizes. Match the bytes already charged to BLAS admission.
    enum class MeshBuffer : uint8_t { Result, Vertices, Bind, None };
    template<class Item>
    struct MeshBufferPool
    {
        static constexpr uint64_t Step = RenderScene::BlasAlignment;
        static constexpr size_t Classes = 16;
        static constexpr uint64_t Limit = 32ull << 20;
        std::array<std::vector<Item>,Classes * size_t(MeshBuffer::None)> bins;
        uint64_t bytes = 0;

        // Recycling is independent of the worker's minimum release count.
        // Query headroom for a single retired skin too, but skip unrelated
        // small retirements and a full pool.
        template<class Resources>
        bool NeedsBudget(const Resources& retired) const
        {
            return bytes < Limit && std::any_of(retired.begin(),retired.end(),
                [](const auto& entry) { return entry.kind != MeshBuffer::None; });
        }

        static constexpr bool Eligible(MeshBuffer kind, uint64_t size)
        {
            return kind < MeshBuffer::None && size && size <= Step*Classes && size % Step == 0;
        }
        bool Keep(MeshBuffer kind, uint64_t size, Item& item)
        {
            if (!Eligible(kind,size) || bytes > Limit-size) return false;
            auto& bin = bins[size_t(kind)*Classes + size/Step-1];
            if (bin.size() >= 128) return false;
            // Cache growth is optional. Release normally if the bin cannot grow.
            try { bin.push_back(std::move(item)); }
            catch (const std::bad_alloc&) { return false; }
            bytes += size;
            return true;
        }
        Item Take(MeshBuffer kind, uint64_t size)
        {
            if (!Eligible(kind,size)) return {};
            auto& bin = bins[size_t(kind)*Classes + size/Step-1];
            if (bin.empty()) return {};
            Item item = std::move(bin.back());
            bin.pop_back();
            bytes -= size;
            return item;
        }
        void Clear()
        {
            for (auto& bin : bins) bin.clear();
            bytes = 0;
        }
    };

    // BeginPacket retires the allocator fence before resetting this cursor.
    // The slot belongs to a packet, independent of the displayed frame number.
    struct SceneUploadCursor
    {
        static constexpr uint64_t SlotBytes = 32ull << 20;
        static constexpr uint32_t Slots = 3;
        uint64_t used = 0;

        template<uint64_t Alignment>
        std::optional<uint64_t> Reserve(uint32_t slot, uint64_t bytes)
        {
            static_assert(std::has_single_bit(Alignment) && SlotBytes % Alignment == 0);
            const uint64_t start = (used+Alignment-1) & ~(Alignment-1);
            if (slot >= Slots || !bytes || bytes > SlotBytes-start) return {};
            used = start+bytes;
            return slot*SlotBytes+start;
        }
    };

    // A group copies up to 16 words per lane. Never round a patch out
    // into the next mesh or across untouched rows of a sparse table.
    struct ScatterJob
    {
        uint32_t source, from, to, bytes;
        static constexpr uint32_t Chunk = 4096, Minimum = 16, MaxGroups = 65535;
        static constexpr uint32_t Groups(uint64_t from, uint64_t to, uint64_t size)
        {
            if (!size || ((from|to|size)&3) || size > UINT32_MAX ||
                from > UINT32_MAX-size || to > UINT32_MAX-size) return 0;
            return uint32_t((size+Chunk-1)/Chunk);
        }
    };
    static_assert(sizeof(ScatterJob) == 16);

    // Keep an exact CPU witness, never a strong reference to GPU memory.
    // Separate small maps from larger chains. Even a full cache retains
    // at most 32 MiB of source pixels. The sampled key is only a bucket.
    template<class Image>
    class TextureContents
    {
        struct Entry
        {
            RenderScene::TextureRecord record{};
            std::weak_ptr<Image> image;
            std::vector<uint8_t> pixels;
        };
        std::vector<Entry> entries = std::vector<Entry>(1024 + 128);

        Entry* Bucket(const RenderScene::TextureRecord& record, const uint8_t* src, uint32_t size)
        {
            if (size < 4 || size > 128*1024) return nullptr;
            uint32_t hash = record.Width * 31u + record.Height * 131u + record.Flags;
            for (unsigned i = 0; i < 8; ++i)
            {
                uint32_t word;
                std::memcpy(&word,src + (size-4)*i/7,4);
                hash = (hash ^ word)*16777619u;
            }
            hash ^= hash >> 16;
            return &entries[size <= 16384 ? (hash & 1023u) : 1024u + (hash & 127u)];
        }

    public:
        template<class Create>
        std::shared_ptr<Image> Resolve(const RenderScene::TextureRecord& record, const uint8_t* src,
            uint32_t size, Create create)
        {
            auto* entry = Bucket(record,src,size);
            if (!entry) return create();
            const auto& key = entry->record;
            if (key.Width == record.Width && key.Height == record.Height && key.Flags == record.Flags &&
                entry->pixels.size() == size)
                if (auto match = entry->image.lock(); match && !std::memcmp(src,entry->pixels.data(),size))
                    return match;
            auto image = create();
            if (image)
            {
                entry->pixels.assign(src,src+size);
                entry->record = record;
                entry->image = image;
            }
            return image;
        }

        void Clear() { for (auto& entry : entries) entry = {}; }
    };

    // Priority belongs to the underlying image. Touching any of its slots
    // returns it to normal before the scene is submitted.
    struct TextureAge
    {
        static constexpr uint32_t Idle = 600;
        uint32_t seen = 0;
        bool low = false;

        bool Touch(uint32_t tick)
        {
            seen = tick;
            if (!low) return false;
            low = false;
            return true;
        }

        bool Cool(uint32_t tick)
        {
            if (low || tick-seen < Idle) return false;
            low = true;
            return true;
        }
    };

    // Texture slots are one-based in instance records. A committed texture
    // includes the driver's layout and alignment even for a single BC block.
    struct TextureResidency
    {
        struct Size { uint32_t payload, allocation; };
        std::vector<Size> slots = std::vector<Size>(RenderScene::MaxTextureSlots);
        uint64_t payload = 0, allocated = 0;
        uint32_t count = 0, unknown = 0;

        uint32_t Find(uint32_t slot) const
        {
            return slot && slot <= slots.size() && slots[slot-1].payload ? slot : 0;
        }

        uint32_t Damage(uint32_t packed) const
        {
            constexpr auto rows = std::extent_v<decltype(RenderScene::Effects::Damage)>;
            const uint32_t row = packed >> 16;
            return row && row <= rows && Find(packed & 65535u) ? packed : 0;
        }

        void Set(uint32_t index, uint32_t bytes, uint64_t allocation)
        {
            auto& old = slots[index];
            if (old.payload)
            {
                --count;
                payload -= old.payload;
                allocated -= old.allocation;
                if (!old.allocation) --unknown;
            }
            old = {};
            if (!bytes) return;
            // Each slot is at most 2048 square. Don't truncate a failed
            // allocation query (UINT64_MAX) into a plausible size.
            old = {bytes, allocation && allocation <= UINT32_MAX ? uint32_t(allocation) : 0u};
            ++count;
            payload += bytes;
            allocated += old.allocation;
            if (!old.allocation) ++unknown;
        }

        void Clear()
        {
            std::fill(slots.begin(),slots.end(),Size{});
            payload = allocated = count = unknown = 0;
        }
    };

    // Each in-flight descriptor heap catches up independently. A streaming
    // update usually touches only a few of the 8192 bindless slots.
    struct TextureDescriptorVersions
    {
        static constexpr uint32_t GroupSize = 64;
        std::array<uint32_t, RenderScene::MaxTextureSlots> slots{};
        std::array<uint32_t, (RenderScene::MaxTextureSlots + GroupSize - 1) / GroupSize> groups{};
        uint64_t revision = 0;

        void Mark(uint32_t index)
        {
            ++slots[index];
            ++groups[index / GroupSize];
            ++revision;
        }

        template<class Write>
        void SyncFrom(const TextureDescriptorVersions& scene, bool initialize, Write write)
        {
            if (!initialize && revision == scene.revision) return;
            for (uint32_t group = 0; group < groups.size(); ++group)
            {
                if (!initialize && groups[group] == scene.groups[group]) continue;
                const uint32_t end = (std::min)((group + 1u) * GroupSize, RenderScene::MaxTextureSlots);
                for (uint32_t index = group * GroupSize; index < end; ++index)
                {
                    if (!initialize && slots[index] == scene.slots[index]) continue;
                    write(index);
                    slots[index] = scene.slots[index];
                }
                groups[group] = scene.groups[group];
            }
            revision = scene.revision;
        }
    };

    // Texture headers and opacity maps share slot indices. Only adjacent
    // writes can merge since untouched upload slots contain older packets.
    struct TextureUpdates
    {
        std::array<uint64_t,(RenderScene::MaxTextureSlots + 63) / 64> words{};

        void Mark(uint32_t index)
        {
            words[index / 64] |= 1ull << (index % 64);
        }

        template<class Copy>
        void ForEachSpan(Copy copy) const
        {
            uint32_t first = 0, count = 0;
            for (uint32_t word = 0; word < words.size(); ++word)
            {
                for (auto mask = words[word]; mask; mask &= mask - 1)
                {
                    const uint32_t slot = 64u * word + std::countr_zero(mask);
                    if (count && slot != first + count)
                    {
                        copy(first,count);
                        count = 0;
                    }
                    if (!count) first = slot;
                    ++count;
                }
            }
            if (count) copy(first,count);
        }
    };

    struct InstanceMeta
    {
        uint32_t triangleOffset; // word offset of packed normals
        uint32_t albedoAndFlags; // low 24 bits: 0xBBGGRR average tint, high 8 bits: Protocol::InstanceFlags
        uint32_t diffuseTexSlot; // 1-based slot in textureData table, 0 = none
        uint32_t meshSlot;       // mesh hash, packed PBR, coating or pane optics, or emissive multiplier bits
        uint32_t uvOffset, colorOffset, tangentOffset, materialSlots;
        float previous[3][4];
        uint32_t motionKind, normalOffset, blockerInfo, extraFlags; // bit 0 static building, remaining bits index opaque faces
        uint32_t surface, layers, tint, damage;
        float current[3][4]; // deferred hit material frame
        uint32_t historyOwner, poseDeltaOffset; // high bit tags a rigid detail page, never a pose address

        // A live TLAS slot and its metadata always carry identical current
        // transforms. Compare the remaining fields, including previous motion.
        bool Changed(const InstanceMeta& old, bool transformChanged) const
        {
            return transformChanged || historyOwner != old.historyOwner || poseDeltaOffset != old.poseDeltaOffset ||
                std::memcmp(this,&old,MetaCurrent) != 0;
        }
    };
    static_assert(sizeof(InstanceMeta) == MetaStride);
    static_assert(offsetof(InstanceMeta, triangleOffset) == MetaTriangleOffset);
    static_assert(offsetof(InstanceMeta, albedoAndFlags) == MetaAlbedoAndFlags);
    static_assert(offsetof(InstanceMeta, diffuseTexSlot) == MetaDiffuseTexSlot);
    static_assert(offsetof(InstanceMeta, meshSlot) == MetaMeshSlot);
    // ConfirmReceiver and ResolveMaterial read the header with one Load4.
    static_assert(MetaTriangleOffset == 0 && MetaAlbedoAndFlags == 4 &&
                  MetaDiffuseTexSlot == 8 && MetaMeshSlot == 12);
    static_assert(offsetof(InstanceMeta, uvOffset) == MetaUvOffset);
    static_assert(offsetof(InstanceMeta, colorOffset) == MetaColorOffset);
    static_assert(offsetof(InstanceMeta, tangentOffset) == MetaTangentOffset);
    static_assert(offsetof(InstanceMeta, materialSlots) == MetaMaterialSlots);
    static_assert(offsetof(InstanceMeta, previous) == MetaPrevious);
    static_assert(offsetof(InstanceMeta, motionKind) == MetaMotionKind);
    static_assert(offsetof(InstanceMeta, normalOffset) == MetaNormalOffset);
    static_assert(offsetof(InstanceMeta, blockerInfo) == MetaBlockerInfo);
    static_assert(offsetof(InstanceMeta, extraFlags) == MetaExtraFlags);
    static_assert(MetaMasonry == RenderScene::InstanceFlags::Masonry);
    static_assert(MetaPavement == RenderScene::InstanceFlags::Pavement);
    static_assert(offsetof(InstanceMeta, surface) == MetaSurface);
    static_assert(offsetof(InstanceMeta, layers) == MetaLayers);
    static_assert(offsetof(InstanceMeta, tint) == MetaTint);
    static_assert(offsetof(InstanceMeta, damage) == MetaDamage);
    static_assert(offsetof(InstanceMeta, historyOwner) == MetaHistoryOwner);
    static_assert(offsetof(InstanceMeta, poseDeltaOffset) == MetaPoseDeltaOffset);
    static_assert(offsetof(InstanceMeta,current) == MetaCurrent);
    static_assert(offsetof(InstanceMeta,historyOwner) == MetaCurrent + sizeof(InstanceMeta::current));
    static_assert(offsetof(InstanceMeta,poseDeltaOffset) + sizeof(uint32_t) == MetaStride);

    // Unlike texture headers, metadata spans are filled from a complete
    // CPU mirror. Bridge small holes and keep the largest remaining gaps
    // when the copy budget fills. Rows arrive in increasing TLAS order.
    struct MetadataUpdates
    {
        struct Span { uint32_t start, end; };
        static constexpr uint32_t MaxCopies = 24;
        static constexpr uint32_t MergeGap = 32;
        Span ranges[MaxCopies]{};
        uint32_t copies = 0, changed = 0;

        void Mark(uint32_t row, bool sparse)
        {
            ++changed;
            if (copies)
            {
                const auto gap = row - ranges[copies-1].end;
                if (!sparse || gap <= MergeGap || (copies == MaxCopies && !MakeRoom(gap)))
                {
                    ranges[copies-1].end = row+1;
                    return;
                }
            }
            ranges[copies++] = {row,row+1};
        }

        const Span* begin() const { return ranges; }
        const Span* end() const { return ranges+copies; }

    private:
        bool MakeRoom(uint32_t gap)
        {
            uint32_t join = copies;
            for (uint32_t j = 1; j < copies; ++j)
            {
                const auto hole = ranges[j].start - ranges[j-1].end;
                if (hole < gap) { gap = hole; join = j; }
            }
            if (join == copies) return false;
            ranges[join-1].end = ranges[join].end;
            for (uint32_t j = join+1; j < copies; ++j) ranges[j-1] = ranges[j];
            --copies;
            return true;
        }
    };

    // Both pinned-slot comparability and static reuse need the same byte
    // comparison. Motion packets can bypass it entirely.
    struct StaticTailMatch
    {
        bool checked = false, equal = false;

        template<class Compare>
        bool Matches(Compare compare)
        {
            if (!checked)
            {
                equal = compare();
                checked = true;
            }
            return equal;
        }
    };

    // Attribute offsets are in words, GPU allocations and copies in bytes.
    // A full repack uploads every resident mesh again. Permit one optional
    // growth step at the initial capacity when both buffers fit comfortably.
    struct AttributePlan
    {
        static constexpr uint64_t Initial = 96ull << 20;
        static constexpr uint64_t FirstGrowth = Initial + Initial / 2;

        static constexpr bool NearLimit(uint64_t bytes, uint32_t words)
        {
            return bytes == Initial && uint64_t(words)*4 + (4ull << 20) >= bytes;
        }

        uint64_t capacity, copyBytes = 0;
        bool repack = false;

        constexpr bool PreferMigration(uint32_t words, uint64_t headroom) const
        {
            return repack && capacity == Initial && uint64_t(words)*4 <= FirstGrowth &&
                CanDeferSceneRelease(headroom,FirstGrowth,false);
        }

        constexpr AttributePlan(uint64_t bytes, uint32_t previousWords, uint32_t words, uint64_t freeWords)
            : capacity(bytes)
        {
            const uint64_t end = uint64_t(words) * 4;
            if (end <= bytes) return;
            if (end - freeWords * 4 <= bytes)
            {
                repack = true;
                return;
            }
            const uint64_t grown = (std::max)(bytes + bytes / 2, Initial);
            capacity = ((std::max)(grown,end) + 65535) & ~uint64_t(65535);
            copyBytes = uint64_t(previousWords) * 4;
        }
    };

    // The four bits match the output lists of GatherInstances. The visibility
    // masks below are DXR InstanceMask values, not the output list indices.
    struct TopPlan
    {
        static constexpr uint32_t Panes = 1, Emitters = 2, Shadows = 4, World = 8;
        static constexpr uint32_t ReflectorMask = 0x40;
        static constexpr uint32_t MediumMask = 0x80;
        static constexpr uint32_t WorldMask = MainInstanceMask;

        static constexpr uint32_t HitAttributes(bool dynamic, uint32_t flags, uint32_t surface)
        {
            namespace S = RenderScene::SurfaceFlags;
            // Keep the flag stable across the first frame and motion updates.
            // Static rigid materials can still use object-space dirt or wetness.
            const bool flakes = (surface & (S::FlakeFinish | S::LodTransition)) == S::FlakeFinish;
            return dynamic || (flags & RenderScene::InstanceFlags::DynamicRigid) || flakes ? LocalHitPosition : 0u;
        }

        static constexpr uint32_t SurfaceMask(uint32_t flags)
        {
            namespace I = RenderScene::InstanceFlags;
            if (flags & I::Layer) return 0x10u;
            const uint32_t pane = ((flags & I::ThinTransmissive) ? StorefrontMask : 0u) |
                                  ((flags & I::ThinGlass) ? ThinPaneMask : 0u);
            if (pane) return pane;
            return ((flags & I::EmissiveOnly) ? 0u : 1u) | ((flags & I::Emissive) ? 4u : 0u);
        }

        // RX 7600M XT on the Windows driver faults in the main TLAS build
        // after warm-up, including with CPU subset generation. Keep the
        // exact instance count and restrict refits to motion packets there.
        static constexpr bool SupportsStableTop(uint32_t vendor, uint32_t device, bool radv)
        {
            return radv || vendor != 0x1002u || device != 0x7480u;
        }

        // Enter at 1/12 savings and leave below 1/16. Near the crossover
        // keep the current layout instead of rebuilding both ways.
        static constexpr bool CompactWorld(uint32_t count, uint32_t world, bool stable, bool compact)
        {
            if (!world || world >= count || count-world < 128u) return false;
            return !stable || (count-world) * (compact ? 16u : 12u) >= count;
        }

        // Round both world layouts to two upload blocks so small streaming
        // changes can use PERFORM_UPDATE. Padding always references live BLAS.
        static constexpr uint32_t Capacity(uint32_t count, bool stable, uint32_t previous = 0)
        {
            constexpr uint32_t block = 128u;
            static_assert(RenderScene::MaxInstances % block == 0);
            if (!stable || count < 512u) return count;
            const auto rounded = (count + block - 1u) & ~(block - 1u);
            // Keep one spare block on a small contraction. Traffic near a
            // boundary can then return without two consecutive rebuilds.
            if (count >= 4096u && previous == rounded + block && previous <= RenderScene::MaxInstances)
                return previous;
            return rounded;
        }

        static constexpr bool HighChurn(uint32_t count, uint32_t replacements, uint32_t changed)
        {
            return replacements * 16u > count || changed * 2u > count;
        }

        static constexpr bool SameLayout(uint32_t previous, uint32_t next, uint32_t oldWorld, uint32_t world)
        {
            return previous && previous == next && bool(oldWorld) == bool(world);
        }

        static constexpr uint32_t Lists(uint32_t masks)
        {
            return ((masks & PaneMask) ? Panes : 0u) | ((masks & 4) ? Emitters : 0u) |
                   ((masks & 1) ? Shadows : 0u) | ((masks & WorldMask) ? World : 0u);
        }

        // A mask or layout change moves the packed ranges. Write every
        // active list in that case. In-place BLAS refits keep addresses.
        uint32_t build, gather;
        constexpr TopPlan(bool layoutChanged, uint32_t descriptorMasks, uint32_t poseMasks)
            : build(layoutChanged ? 15u : Lists(descriptorMasks | poseMasks)),
              gather(layoutChanged ? 15u : Lists(descriptorMasks)) {}

        constexpr bool Main(bool compact) const { return !compact || (build & World); }
    };

    struct QueryBox
    {
        float lo[3], hi[3];
        unsigned kind;
        bool valid;

        bool operator==(const QueryBox&) const = default;
    };
    inline QueryBox WorldBounds(const auto& bottom, const float (&transform)[3][4])
    {
        QueryBox box{};
        float local[2][3];
        if (!bottom.LocalBounds(local)) return box;
        for (int a = 0; a < 3; ++a)
        {
            const auto& row = transform[a];
            float lo = row[3]-0.05f, hi = row[3]+0.05f;
            for (int k = 0; k < 3; ++k)
            {
                float u = row[k]*local[0][k], v = row[k]*local[1][k];
                lo += (std::min)(u,v);
                hi += (std::max)(u,v);
            }
            box.lo[a] = lo;
            box.hi[a] = hi;
            if (!std::isfinite(lo) || !std::isfinite(hi)) return box;
        }
        box.valid = true;
        return box;
    }

    // Keep the exact BLAS selected for each moving input through Evaluate.
    // The density probe can stop at the first gap. Descriptor packing then
    // visits all inputs once, including gaps, in physical slot order.
    template<class Mesh>
    class DescriptorMeshes
    {
        std::vector<Mesh*> prefix;
        mutable std::vector<std::optional<QueryBox>> bounds;
        uint32_t checked = 0;

    public:
        void BeginPacket(uint32_t moving)
        {
            prefix.assign(moving,nullptr);
            bounds.clear();
            checked = 0;
        }

        template<class Resolve>
        bool Dense(Resolve resolve)
        {
            if (checked) return prefix[checked-1] != nullptr;
            while (checked < prefix.size())
            {
                auto* mesh = resolve(checked);
                prefix[checked++] = mesh;
                if (!mesh) return false;
            }
            return true;
        }

        template<class Resolve>
        Mesh* Get(uint32_t input, Resolve resolve)
        {
            if (input < checked) return prefix[input];
            auto* mesh = resolve(input);
            if (input < prefix.size()) prefix[input] = mesh;
            return mesh;
        }

        const Mesh* Moving(size_t input) const { return prefix[input]; }

        // Visibility, lighting revisions and ray reuse share the same pose
        // and transform. Cache by input, including invalid pose bounds.
        const QueryBox* MovingBounds(size_t input, const float (&transform)[3][4]) const
        {
            const auto* mesh = Moving(input);
            if (!mesh) return nullptr;
            if (bounds.empty()) bounds.resize(prefix.size());
            auto& box = bounds[input];
            if (!box) box = WorldBounds(*mesh,transform);
            return &*box;
        }
    };

    // Repeated static placements share a BLAS. Cache only the base pool,
    // after eviction and upload, so page IDs cannot alias ordinary meshes.
    // A collision falls back to the full 64-bit lookup. Prefix-only packets
    // do not touch the table.
    template<class Mesh>
    class StaticMeshCache
    {
        struct Entry { uint64_t id; Mesh* mesh; };
        std::vector<Entry> entries;

    public:
        uint64_t hits = 0, requests = 0;

        void BeginPacket(uint32_t count)
        {
            entries.assign(std::bit_ceil((std::min)(count,4096u)),Entry{});
        }

        template<class Resolve>
        Mesh* Find(uint64_t id, Resolve resolve)
        {
            ++requests;
            auto& entry = entries[InstanceIndex::Hash(id,0) & (entries.size()-1)];
            if (entry.id == id && entry.mesh)
            {
                ++hits;
                return entry.mesh;
            }
            entry = {id,resolve()};
            return entry.mesh;
        }
    };

    // A pin or a missing BLAS consumes an input but emits no descriptor.
    // Fill its hole from the far end of the permutation until a live entry
    // is found. Every surviving slot below the final count stays in place.
    // Keep the original permutation intact for matching the next packet.
    class DescriptorSlots
    {
        uint32_t front = 0, end;
        bool stable;

    public:
        constexpr DescriptorSlots(uint32_t count, bool preserve) : end(count), stable(preserve) {}

        constexpr bool Next(uint32_t placed, uint32_t& slot)
        {
            if (front == end) return false;
            slot = stable && placed < front ? --end : front++;
            return true;
        }
    };

    // Static copies of the same mesh can have the same owner. Keep their
    // slots distinct even when placements are mirrored across two axes.
    constexpr uint32_t SlotLocation(const RenderScene::Instance& instance)
    {
        uint32_t key = 0;
        for (const auto& row : instance.Transform)
            key = RenderScene::MixSceneWord(key,std::bit_cast<uint32_t>(row[3]));
        return key;
    }

    // When both actor count and static contents change, a surviving
    // static object's packet index often moved by exactly the actor count delta.
    // Probe this one-to-one translation before hashing unmatched keys.
    constexpr uint32_t RebaseInput(uint32_t input, uint32_t oldBegin, uint32_t oldEnd,
        uint32_t begin, uint32_t end)
    {
        if (input < oldBegin || input >= oldEnd || input-oldBegin >= end-begin)
            return UINT32_MAX;
        return begin + (input-oldBegin);
    }

    // Shift a byte-identical static suffix when the actor count changes.
    // Both slot keys and input indices are in physical order. The common
    // actor prefix stays in place. The caller rebuilds changed actor slots.
    template<class Key>
    void MoveWorldSlots(std::vector<uint32_t>& order, std::vector<Key>& keys,
        uint32_t previous, uint32_t current)
    {
        static_assert(std::is_trivially_copyable_v<Key>);
        const auto count = order.size() - previous;
        const auto size = current + count;
        if (current > previous)
        {
            order.resize(size);
            keys.resize(size);
        }
        // Preserve absolute descriptor IDs in the intersection. Move only
        // the displaced edge to the space freed at the opposite end.
        const auto moved = (std::min)(count,size_t(current > previous ? current-previous : previous-current));
        if (moved)
        {
            const size_t from = current > previous ? previous : previous + count - moved;
            const size_t to = current > previous ? size - moved : current;
            std::memmove(keys.data()+to,keys.data()+from,moved*sizeof(Key));
            std::memmove(order.data()+to,order.data()+from,moved*sizeof(uint32_t));
            for (size_t i = current; i < size; ++i)
                order[i] = order[i] - previous + current;
        }
        if (current < previous)
        {
            order.resize(size);
            keys.resize(size);
        }
    }

    // Rendering the same packet again advances the baseline for the next
    // build. Its previous transforms still describe only the original frame.
    struct SceneMotionFrames
    {
        uint32_t baseline = 0, built = 0;

        void Built(uint32_t frame) { baseline = built = frame; }
        void Reused(uint32_t frame) { baseline = frame; }
        bool Consecutive(uint32_t frame) const { return baseline + 1u == frame; }
        bool Current(uint32_t frame) const { return built == frame; }
    };

    // Call only for a matched instance on consecutive frames. Articulated
    // vertices can move independently of an unchanged object transform.
    inline uint32_t InstanceMotionKind(const float (&current)[3][4], const float (&previous)[3][4],
        uint32_t poseDeltaOffset)
    {
        const bool deformed = poseDeltaOffset && !(poseDeltaOffset & 0x80000000u);
        return deformed || std::memcmp(current,previous,sizeof(current)) ? MotionReproject : MotionStationary;
    }

    struct PoseState
    {
        bool deform = false;
        std::vector<uint8_t> pose; // Exact GPU input for the resident BLAS.
        std::array<uint64_t,3> weightedBones{};
        size_t bindPaletteBytes = 0;
        size_t pendingPose = 0;

        template<class Visit>
        bool VisitWeightedBones(Visit visit) const
        {
            for (size_t word = 0; word < weightedBones.size(); ++word)
                for (auto mask = weightedBones[word]; mask; mask &= mask-1)
                {
                    const size_t offset = (64*word + std::countr_zero(mask))*48;
                    if (offset+48 > pose.size() || !visit(offset)) return false;
                }
            return true;
        }

        static bool SameBone(const uint8_t* a, const uint8_t* b, float tolerance)
        {
            if (!std::memcmp(a, b, 48)) return true;
            if (!(tolerance > 0.f)) return false;
            float fa[12], fb[12];
            std::memcpy(fa, a, 48);
            std::memcpy(fb, b, 48);
            const float linearTol = tolerance * 0.25f;
            for (int i = 0; i < 9; ++i)
                if (!(std::fabs(fa[i] - fb[i]) <= linearTol)) return false;
            for (int i = 9; i < 12; ++i)
                if (!(std::fabs(fa[i] - fb[i]) <= tolerance)) return false;
            return true;
        }

        bool SamePose(const uint8_t* palette, size_t bytes, float tolerance = 0.f) const
        {
            if (pose.size() != bytes) return false;
            if (!std::memcmp(pose.data(), palette, bytes)) return true;
            if (deform || !(tolerance > 0.f) || (bytes % 48u)) return false;
            for (size_t offset = 0; offset < bytes; offset += 48)
                if (!SameBone(pose.data() + offset, palette + offset, tolerance)) return false;
            return true;
        }

        bool SameWeightedPose(const uint8_t* palette, size_t bytes, float tolerance = 0.f) const
        {
            if (deform || pose.size() != bytes || bindPaletteBytes != bytes) return false;
            return VisitWeightedBones([&](size_t offset) {
                return SameBone(pose.data()+offset, palette+offset, tolerance);
            });
        }

        // Match Skin in dxrskin.hlsl. Each vertex is either in bind position
        // or a convex combination of transforms with nonzero byte weights.
        bool LocalPoseBounds(const float (&bounds)[2][3], float (&out)[2][3]) const
        {
            std::memcpy(out, bounds, sizeof(bounds));
            if (pose.empty() || pose.size() % 48) return false;
            auto includeAxis = [&](int a, float lo, float hi) {
                if (!std::isfinite(lo) || !std::isfinite(hi)) return false;
                out[0][a] = (std::min)(out[0][a],lo);
                out[1][a] = (std::max)(out[1][a],hi);
                return true;
            };
            if (deform)
            {
                // All 27 nodes can contribute to the trilinear dent field.
                if (pose.size() < 48 + 27*12) return false;
                for (size_t offset = 48; offset < 48 + 27*12; offset += 12)
                {
                    float delta[3];
                    std::memcpy(delta, pose.data()+offset, sizeof(delta));
                    for (int a = 0; a < 3; ++a)
                        if (!includeAxis(a,bounds[0][a]+delta[a],bounds[1][a]+delta[a])) return false;
                }
                return true;
            }

            auto expand = [&](size_t offset) {
                float m[12];
                std::memcpy(m, pose.data()+offset, sizeof(m));
                for (int a = 0; a < 3; ++a)
                {
                    float lo = m[9+a], hi = lo;
                    for (int k = 0; k < 3; ++k)
                    {
                        const float u = m[3*k+a]*bounds[0][k], v = m[3*k+a]*bounds[1][k];
                        lo += (std::min)(u,v);
                        hi += (std::max)(u,v);
                    }
                    if (!includeAxis(a,lo,hi)) return false;
                }
                return true;
            };
            // A resized palette can activate indices skipped at bind time.
            if (pose.size() == bindPaletteBytes) return VisitWeightedBones(expand);
            for (size_t offset = 0; offset < pose.size(); offset += 48)
                if (!expand(offset)) return false;
            return true;
        }
    };

    // Palette records have packet lifetime. Resolve repeated writes before
    // comparing with the resident pose or reserving any GPU staging memory.
    template<class Mesh>
    struct PosePlan
    {
        struct Job
        {
            Mesh* target;
            uint64_t id;
            const uint8_t* palette;
            uint32_t bones;
            bool deform;
            bool copy = true;
            uint64_t offset = 0, scratchOffset = 0;
        };
        std::vector<Job> jobs;
        uint64_t uploadBytes = 0, scratchBytes = 0;
        uint32_t unchanged = 0, unweighted = 0, replaced = 0;

        void Begin()
        {
            jobs.clear();
            uploadBytes = scratchBytes = 0;
            unchanged = unweighted = replaced = 0;
        }

        void Queue(Mesh& mesh, const RenderScene::Geometry& g, const uint8_t* palette)
        {
            const Job job{&mesh,g.Id,palette,g.Reserved,(g.Flags & RenderScene::GeometryFlags::Deform) != 0};
            // A cached index from an earlier packet is only a hint.
            if (mesh.pendingPose < jobs.size() && jobs[mesh.pendingPose].target == &mesh)
            {
                jobs[mesh.pendingPose] = job;
                ++replaced;
                return;
            }
            mesh.pendingPose = jobs.size();
            jobs.push_back(job);
        }

        template<class Keep>
        void Prepare(bool weighted, Keep keep, bool sharePalettes = true, float poseTolerance = 0.f)
        {
            size_t count = 0;
            for (const auto& job : jobs)
            {
                if (!keep(job.id)) continue;
                const auto& mesh = *job.target;
                const auto size = job.bones * 48u;
                if (mesh.deform == job.deform && mesh.SamePose(job.palette, size, poseTolerance))
                    ++unchanged;
                else if (weighted && !job.deform && mesh.SameWeightedPose(job.palette, size, poseTolerance))
                    ++unweighted;
                else
                {
                    // Consecutive clothing pieces share the same rig. Bind the
                    // same immutable upload range while retaining separate BLAS.
                    auto& dst = jobs[count];
                    dst = job;
                    const bool share = sharePalettes && count && jobs[count-1].bones == job.bones &&
                        !std::memcmp(jobs[count-1].palette,job.palette,size);
                    dst.offset = share ? jobs[count-1].offset : uploadBytes;
                    dst.copy = !share;
                    if (!share) uploadBytes += size;
                    dst.scratchOffset = (scratchBytes + 255) & ~uint64_t(255);
                    scratchBytes = dst.scratchOffset + mesh.updateScratchBytes;
                    ++count;
                }
            }
            jobs.resize(count);
        }
    };
}
