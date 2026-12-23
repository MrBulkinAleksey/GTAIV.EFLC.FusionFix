#pragma once

#include "scene.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace RenderScene
{
    // A missing DXGI budget leaves the allocation result authoritative.
    // Divide the remaining bytes to avoid overflow on invalid size reports.
    constexpr bool FitsLocalBudget(uint64_t budget, uint64_t usage, uint64_t bytes, uint32_t count)
    {
        return !budget || !count || (usage <= budget && bytes <= (budget - usage) / count);
    }

    // Pick once when the renderer connects. Changing tier capacities in
    // flight would invalidate texture slots retained across motion packets.
    constexpr uint32_t SelectBlasBudgetMiB(int configured, uint64_t localBudgetBytes)
    {
        if (configured > 0)
            return std::clamp(uint32_t(configured), MinBlasBudgetMiB, MaxBlasBudgetMiB);
        if (!localBudgetBytes) return DefaultBlasBudgetMiB;
        const uint64_t mib = localBudgetBytes >> 20;
        if (mib >= 14000) return 1536;
        if (mib >= 10000) return 1024;
        if (mib >= 6500) return 768;
        return 512;
    }

    // Check both packet space and streaming cost before locking the first mip.
    struct CompressedUploadPlan
    {
        uint32_t levels;
        uint64_t bytes;
        uint32_t cost;

        bool Fits(uint64_t space, uint32_t remaining) const
        {
            return levels && bytes <= space && cost <= remaining;
        }
    };

    inline CompressedUploadPlan PlanCompressedUpload(TextureRecord texture, uint32_t availableLevels)
    {
        if (!availableLevels || !(texture.Flags & TextureFlags::FormatMask)) return {};
        texture.Flags = (texture.Flags & ~TextureFlags::MipMask) |
            ((std::min)(availableLevels, MaxTextureMips) << TextureFlags::MipShift);
        const auto bytes = TexturePayloadBytes(texture);
        return {TextureUploadLevels(texture), bytes, bytes >= (512u << 10) ? 2u : 1u};
    }

    // Slots belong to the shared instance table. Sorting the input snapshot
    // remaps indices to slots without changing the last payload for each slot.
    template<class Matrix>
    class PublishedPoses
    {
        static_assert(std::is_trivially_copyable_v<Matrix>);
        using Palette = std::shared_ptr<const std::vector<Matrix>>;
        struct Entry { uint64_t mesh; Palette palette; };
        std::vector<Entry> slots;

    public:
        void Reset(size_t count)
        {
            slots.clear();
            slots.resize(count);
        }

        void Record(size_t slot, uint64_t mesh, const Palette& palette)
        {
            if (slot < slots.size()) slots[slot] = {mesh,palette};
        }

        // Preserve the actual last upload across a membership change, including
        // skipped cadence frames. A recycled index alone never identifies a pose.
        void Carry(size_t slot, const PublishedPoses& old, size_t prior, uint64_t mesh)
        {
            if (slot < slots.size() && prior < old.slots.size() && old.slots[prior].mesh == mesh)
                slots[slot] = old.slots[prior];
        }

        // Clothing and articulated parts often share the whole rig. Remember
        // one equal immutable pair per packet. Hold both owners while slots
        // are replaced so a recycled vector address can never produce a hit.
        struct Comparison
        {
            Palette uploaded, current;
        };

        bool Matches(size_t slot, uint64_t mesh, const Palette& palette, Comparison* equal = nullptr) const
        {
            if (slot >= slots.size() || slots[slot].mesh != mesh || !palette || palette->empty()) return false;
            const auto& last = slots[slot].palette;
            if (last == palette) return true;
            if (equal && equal->uploaded == last && equal->current == palette) return true;
            if (!last || last->size() != palette->size() ||
                std::memcmp(last->data(),palette->data(),palette->size() * sizeof(Matrix))) return false;
            if (equal) *equal = {last,palette};
            return true;
        }
    };

    // Only the visibility list changes when a live prop replaces a static
    // one. Older snapshots own their own indices and share the source rows.
    template<class T>
    struct FilteredInstances
    {
        std::shared_ptr<const std::vector<T>> source;
        std::vector<size_t> rows;

        template<class Keep>
        FilteredInstances(std::shared_ptr<const std::vector<T>> data, Keep keep) : source(std::move(data))
        {
            rows.reserve(source->size());
            for (size_t i=0; i<source->size(); ++i)
                if (keep((*source)[i])) rows.push_back(i);
        }

        size_t size() const { return rows.size(); }
        const T& operator[](size_t i) const { return (*source)[rows[i]]; }

        bool Matches(const FilteredInstances& other) const
        {
            if (source == other.source) return rows == other.rows;
            if (size() != other.size()) return false;
            for (size_t i=0; i<size(); ++i)
                if (!((*this)[i] == other[i])) return false;
            return true;
        }
    };

    // Collect and query in immutable source order. A mesh can occur at
    // several placements with different texture tiers or animated samplers.
    // PlacementSets may pin a row after packing, so resolve its visibility
    // against the committed packet before publishing an emitter.
    class PublishedTextureRows
    {
        struct Entry { size_t source; uint32_t packet; };
        std::vector<Entry> rows;
    public:
        void Clear() { rows.clear(); }
        bool Empty() const { return rows.empty(); }
        void Record(size_t source, uint32_t packet) { rows.push_back({source,packet}); }

        const Instance* Find(size_t source, const Instance* instances, size_t& cursor) const
        {
            while (cursor < rows.size() && rows[cursor].source < source) ++cursor;
            if (cursor >= rows.size() || rows[cursor].source != source) return nullptr;
            const auto& item = instances[rows[cursor].packet];
            return item.ResidencyOnly() || !item.DiffuseTextureSlot ? nullptr : &item;
        }
    };

    // Half-open range to copy into a persistent GPU buffer. A shorter
    // draw only changes the count when its entire prefix is unchanged.
    struct BufferRange { size_t begin, end; };

    template<class T>
    BufferRange ChangedRange(const std::vector<T>& prior, const T* data, size_t count)
    {
        const auto common = (std::min)(prior.size(),count);
        size_t first = 0, end = count;
        while (first < common && !std::memcmp(&prior[first],data+first,sizeof(T))) ++first;
        if (count <= prior.size())
            while (end > first && !std::memcmp(&prior[end-1],data+end-1,sizeof(T))) --end;
        return {first,end};
    }

    // A small reservation for requests that lost the last packet's budget.
    // Keys are opaque and never dereferenced. Only a fresh request can spend
    // a reservation. Unseen keys expire after one full packet.
    template<class Key, class Hash>
    struct TextureBacklog
    {
        struct Request { uint64_t first, seen; unsigned boost, cost, allowance; };
        std::unordered_map<Key,Request,Hash> waiting;
        std::vector<Request*> order;
        uint64_t generation = 0;
        uint32_t reserved = 0, served = 0, longest = 0;

        void Begin(uint64_t next, uint32_t capacity)
        {
            order.clear();
            for (auto it = waiting.begin(); it != waiting.end(); )
            {
                auto& r = it->second;
                if (r.seen != generation) { it = waiting.erase(it); continue; }
                r.allowance = 0;
                order.push_back(&r);
                ++it;
            }
            generation = next;
            // The common compressed path costs one or two units.
            const auto selected = (std::min)(capacity/8,uint32_t(order.size()));
            reserved = 0;
            if (!selected) return;
            // Each packet of age eventually outweighs even the closest
            // approaching surface. Equal ranks prefer the older request.
            const auto before = [next](const Request* a, const Request* b) {
                const auto x = next-a->first+a->boost, y = next-b->first+b->boost;
                return x != y ? x > y : a->first < b->first;
            };
            std::partial_sort(order.begin(),order.begin()+selected,order.end(),before);
            for (uint32_t i=0; i<selected; ++i)
            {
                auto& r = *order[i];
                // An uncompressed Detailed map can need 16 of 20 units.
                // Give an aged head request one chance at its full cost
                // before earlier, cheaper draws consume the entire packet.
                const bool aged = !i && next-r.first >= 6;
                r.allowance = aged ? (std::min)(capacity,(std::max)(2u,r.cost)) : 2u;
                reserved += r.allowance;
                if (reserved+2 > capacity/4) break;
            }
            order.clear();
        }

        static unsigned Priority(float distanceSq, float approach)
        {
            return (distanceSq < 225.f ? 4u : distanceSq < 2025.f ? 2u : 0u) +
                (approach > 0.f ? 2u : 0u);
        }

        uint32_t Available(const Key& key, uint32_t left) const
        {
            if (!reserved) return left;
            auto it = waiting.find(key);
            const auto own = it == waiting.end() ? 0u : it->second.allowance;
            return left - (std::min)(reserved-own,left);
        }

        void Defer(const Key& key, unsigned boost, unsigned cost = 2)
        {
            auto it = waiting.find(key);
            if (it == waiting.end())
            {
                if (waiting.size() < 2048) waiting.emplace(key,Request{generation,generation,boost,cost,0u});
                return;
            }
            auto& r = it->second;
            r.boost = r.seen == generation ? (std::max)(r.boost,boost) : boost;
            r.cost = (std::max)(cost,r.cost);
            r.seen = generation;
        }

        void Complete(const Key& key)
        {
            if (waiting.empty()) return;
            const auto it = waiting.find(key);
            if (it == waiting.end()) return;
            reserved -= it->second.allowance;
            longest = (std::max)(longest,uint32_t(generation-it->second.first));
            ++served;
            waiting.erase(it);
        }
    };

    // Weighted lanes reserve work for later producers only while they have
    // demand. Unused capacity is available to the remaining lanes.
    struct UploadBudget
    {
        enum Lane : unsigned { Actor, Rigid, World, Count };
        std::array<size_t,Count> remaining{}, allowance{};
        size_t free = 0;

        // A new animated mesh needs a BLAS, a posed UAV, immutable bind
        // data and skinning. Leave room for at least one such upload even
        // under pressure when the other two lanes have reserved their share.
        static constexpr size_t MeshCost(bool posed, size_t capacity, size_t indices = 0)
        {
            // One extra unit per 2048 triangles limits dense uploads without
            // letting one landmark exhaust the whole packet.
            const size_t geometry = (std::min)(size_t(4),indices / (3u*2048u));
            const size_t available = (std::max)(size_t(1),capacity-2*(capacity/4));
            return (std::min)(available,geometry + (posed ? 5u : 1u));
        }

        void Begin(size_t capacity)
        {
            free = capacity;
            allowance = {capacity/4,capacity/4,capacity/4};
        }
        bool Admit(Lane lane, size_t cost)
        {
            remaining[lane] -= (std::min)(remaining[lane],cost);
            size_t reserved = 0;
            for (unsigned i=0; i<Count; ++i)
                if (i != lane) reserved += (std::min)(remaining[i],allowance[i]);
            if (cost > free || free-cost < reserved) return false;
            allowance[lane] -= (std::min)(allowance[lane],cost);
            free -= cost;
            return true;
        }
    };

    // World rows usually survive changes in the actor prefix. Recheck the
    // mesh ID on every access so a reorder or a clipped tail needs no rebuild.
    // Map node addresses survive rehash. Invalidate before any erasure.
    template<class Cost>
    class MeshCosts
    {
        using Map = std::unordered_map<uint64_t,Cost>;
        Map entries;
        std::vector<typename Map::value_type*> world;

    public:
        MeshCosts() = default;
        MeshCosts(const MeshCosts&) = delete;
        MeshCosts& operator=(const MeshCosts&) = delete;

        Cost& operator[](uint64_t id) { return entries[id]; }
        Cost& At(uint64_t id) { return entries.at(id); }
        Cost* Find(uint64_t id)
        {
            const auto it = entries.find(id);
            return it == entries.end() ? nullptr : &it->second;
        }

        void SetWorldSize(size_t count) { world.resize(count,nullptr); }
        Cost& World(size_t row, uint64_t id)
        {
            auto& node = world[row];
            if (!node || node->first != id)
                node = &*entries.try_emplace(id).first;
            return node->second;
        }

        void Clear()
        {
            world.clear();
            entries.clear();
        }

        template<class Expired>
        void Sweep(Expired expired)
        {
            world.clear();
            std::erase_if(entries,[&](const auto& pair) { return expired(pair.second); });
        }
    };

    // Producer-side transaction over placements. Mesh uploads may span packets.
    // The consumer builds pinned geometry but never exposes an incomplete set.
    class PlacementSets
    {
    public:
        enum class Reason { Ready, Source, Capacity, Upload, Pose, Invalid, Awaiting };
        struct Set
        {
            uint64_t frame = 0, committed = 0;
            uint32_t expected = 0;
            Reason reason = Reason::Ready;
            std::vector<uint32_t> slots;
            std::vector<Instance> previous;
            std::array<float,3> origin{};
            uint32_t firstMissing = 0;
            bool relocating = false;
            void Reject(Reason why)
            {
                if (reason == Reason::Ready || reason == Reason::Awaiting) reason = why;
            }
        };
        struct Result { uint32_t pending = 0, kept = 0, pinned = 0, awaiting = 0; };
        void Begin(uint64_t generation) { current = generation; }
        static const char* Name(Reason why)
        {
            constexpr const char* names[] = {"ready","source","capacity","upload","pose","invalid","awaiting"};
            return names[unsigned(why)];
        }
        Set* Find(uint64_t id)
        {
            if (!id) return nullptr;
            const auto it = sets.find(id);
            return it != sets.end() && it->second.frame == current ? &it->second : nullptr;
        }
        void Clip(uint64_t id)
        {
            if (auto* set = Find(id)) set->Reject(Reason::Capacity);
        }
        Set& Expect(uint64_t id)
        {
            auto& set = sets[id];
            if (set.frame != current)
            {
                set.slots.clear();
                set.reason = Reason::Ready;
                set.expected = 0;
                set.frame = current;
                set.relocating = false;
            }
            ++set.expected;
            return set;
        }

        // A cursor belongs to one admission pass. Do not retain it across
        // Commit, which erases absent placements.
        struct Cursor { uint64_t id = 0; Set* set = nullptr; };
        Set& Expect(uint64_t id, Cursor& cursor)
        {
            if (cursor.set && cursor.id == id) ++cursor.set->expected;
            else cursor = {id,&Expect(id)};
            return *cursor.set;
        }

        // An explicitly reported live owner can temporarily lose every draw.
        // Do not infer this from an absent key, which means removal.
        void Missing(uint64_t id, const std::array<float,3>& origin, uint32_t frame)
        {
            auto it = sets.find(id);
            if (it == sets.end() || it->second.previous.empty()) return;
            auto& set = Expect(id);
            if (!set.firstMissing) set.firstMissing = frame;
            if (frame-set.firstMissing >= 30) set.previous.clear();
            set.origin = origin;
            set.relocating = true;
            set.Reject(Reason::Source);
        }

        template<class CanKeep, class Retain, class Report>
        Result Commit(Instance* items, uint32_t& count, uint32_t limit, CanKeep canKeep, Retain retain, Report report)
        {
            Result result;
            for (auto it = sets.begin(); it != sets.end();)
            {
                auto& set = it->second;
                if (set.frame != current)
                {
                    it = sets.erase(it);
                    continue;
                }
                if (set.expected != set.slots.size() && set.reason == Reason::Ready)
                    set.Reject(Reason::Capacity);
                if (set.reason == Reason::Ready)
                {
                    set.previous.resize(set.slots.size());
                    for (size_t j=0; j<set.slots.size(); ++j)
                        set.previous[j] = items[set.slots[j]];
                    set.firstMissing = 0;
                    set.committed = current;
                }
                else
                {
                    ++result.pending;
                    if (set.reason == Reason::Awaiting) ++result.awaiting;
                    const bool keep = !set.previous.empty() && count <= limit && set.previous.size() <= limit-count &&
                        std::all_of(set.previous.begin(),set.previous.end(),canKeep);
                    for (const auto i : set.slots)
                    {
                        items[i].SetResidencyOnly();
                        ++result.pinned;
                    }
                    if (keep)
                    {
                        for (const auto& old : set.previous)
                        {
                            auto& out = items[count++];
                            out = old;
                            retain(out,set);
                        }
                        ++result.kept;
                    }
                    else set.previous.clear();
                    report(it->first,set,keep);
                }
                ++it;
            }
            return result;
        }
    private:
        uint64_t current = 0;
        std::unordered_map<uint64_t,Set> sets;
    };

    // Packed normal/specular and dirt/livery slots have independent lifetimes.
    template<class Valid>
    inline uint32_t FilterTexturePair(uint32_t pair, Valid valid)
    {
        if (!pair) return 0;
        const uint32_t lo = pair & 65535u, hi = pair >> 16;
        return (lo && valid(lo) ? lo : 0u) | (hi && valid(hi) ? hi << 16 : 0u);
    }

    // Reuse a complete prior variant. Moving attachments have their own owner
    // transform. Static LOD siblings keep their individual world positions.
    inline void RefreshPlacement(Instance& old, const PlacementSets::Set& set, const Instance* items,
        const std::array<uint64_t,MaxTextureSlots+1>& recycled)
    {
        if (set.relocating && !set.previous.empty())
        {
            // Keep the relative offsets of attachments and wheels. A meshless
            // owner has no new bone palette to reorient its last complete pose.
            const auto& base = set.previous.front();
            for (int k=0; k<3; ++k)
                old.Transform[k][3] += set.origin[k]-base.Transform[k][3];
        }
        else if (old.Owner)
        {
            const Instance* root = nullptr;
            for (auto i : set.slots)
            {
                const auto& item = items[i];
                if (item.Owner != old.Owner) continue;
                if (!root && !item.PlanarReflector()) root = &item;
                if (item.Id == old.Id)
                {
                    if (set.reason != PlacementSets::Reason::Source)
                    {
                        old = item;
                        old.Contact = 0;
                        return;
                    }
                    root = &item;
                    break;
                }
            }
            if (root && !old.PlanarReflector())
                std::memcpy(old.Transform,root->Transform,sizeof(old.Transform));
        }
        // Per-frame material tables may have changed owner. Discard stale
        // indices and never sample a slot reassigned to an unrelated image.
        const auto valid = [&](uint32_t slot) { return slot <= MaxTextureSlots && recycled[slot] <= set.committed; };
        if (!valid(old.DiffuseTextureSlot)) old.DiffuseTextureSlot = 0;
        if (old.Flags & InstanceFlags::Emissive) old.MaterialSlots &= 0xffffu;
        else old.MaterialSlots = FilterTexturePair(old.MaterialSlots,valid);
        old.Layers = FilterTexturePair(old.Layers,valid);
        if (old.Flags & InstanceFlags::ControlledEmitter) old.Flags &= 0x00ffffffu;
        old.Damage = 0;
        old.Contact = 0;
    }
}
