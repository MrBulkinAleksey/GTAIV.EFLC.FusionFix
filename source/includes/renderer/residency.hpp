#pragma once

#include "scene.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace RenderScene
{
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

        bool Matches(size_t slot, uint64_t mesh, const Palette& palette) const
        {
            if (slot >= slots.size() || slots[slot].mesh != mesh || !palette || palette->empty()) return false;
            const auto& last = slots[slot].palette;
            return last == palette || (last && last->size() == palette->size() &&
                !std::memcmp(last->data(),palette->data(),palette->size() * sizeof(Matrix)));
        }
    };

    // Compare the visible sequence in place. Avoid allocating a replacement
    // snapshot and incrementing every mesh reference when nothing changed.
    template<class T, class Keep>
    bool MatchesFiltered(const std::vector<T>& previous, const std::vector<T>& current, Keep keep)
    {
        size_t next = 0;
        for (const auto& value : current)
        {
            if (!keep(value)) continue;
            if (next == previous.size() || !(previous[next] == value)) return false;
            ++next;
        }
        return next == previous.size();
    }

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

    // Weighted lanes reserve work for later producers only while they have
    // demand. Unused capacity is available to the remaining lanes.
    struct UploadBudget
    {
        enum Lane : unsigned { Actor, Rigid, World, Count };
        std::array<size_t,Count> remaining{}, allowance{};
        size_t free = 0;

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
        else if (!valid(old.MaterialSlots & 65535u) || !valid(old.MaterialSlots >> 16)) old.MaterialSlots = 0;
        if (!valid(old.Layers & 65535u) || !valid(old.Layers >> 16)) old.Layers = 0;
        if (old.Flags & InstanceFlags::ControlledEmitter) old.Flags &= 0x00ffffffu;
        old.Damage = 0;
        old.Contact = 0;
    }
}
