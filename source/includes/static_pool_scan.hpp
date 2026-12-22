#pragma once

#include <algorithm>
#include <bitset>
#include <cstdint>
#include <cstddef>
#include <vector>

namespace GtaIV
{
    // The game indexes the flag array without bounds checks in GetAt.
    // A cached handle must still name the same occupied generation.
    template<class Pool>
    uintptr_t LivePoolEntity(Pool* pool, int32_t handle)
    {
        if (!pool || handle < 0 || (handle & 0x80) || (handle >> 8) >= pool->m_nSize ||
            !pool->m_aFlags || !pool->m_aStorage || pool->m_nStorageSize <= 0)
            return 0;
        const auto slot = handle >> 8;
        if (pool->m_aFlags[slot] != (handle & 0xff)) return 0;
        return reinterpret_cast<uintptr_t>(pool->GetSlot(slot));
    }

    // Queue only model IDs. Native pointers, placement and LOD decisions
    // are always read again when the next scan commits.
    struct LodWarmup
    {
        std::vector<uint16_t> models, approaching;
        std::bitset<1u << 16> queued;
        size_t cursor = 0, incoming = 0;

        void Begin()
        {
            models.clear();
            approaching.clear();
            queued.reset();
            cursor = incoming = 0;
        }

        void Enqueue(uint16_t model, bool ahead = false)
        {
            if (queued[model] || (ahead && approaching.size() >= 96)) return;
            queued.set(model);
            (ahead ? approaching : models).push_back(model);
        }

        bool Pending() const { return cursor < models.size() || incoming < approaching.size(); }

        template<class Visit>
        void Advance(Visit visit)
        {
            // Share the existing slice and byte budget. Give approaching
            // buildings one in four visits while both queues have work.
            for (unsigned i = 0; i < 48 && Pending(); ++i)
            {
                const bool ahead = cursor == models.size() ||
                    (incoming < approaching.size() && (cursor+incoming)%4 == 3);
                if (!visit(ahead ? approaching[incoming++] : models[cursor++])) break;
            }
        }
    };

    // A conservative prefilter for static pools. Only rejected slot generations
    // survive a collection. No entity, model or drawable is retained.
    class StaticPoolScan
    {
        struct Layout
        {
            uintptr_t storage, flags;
            int32_t count, stride;
            bool operator==(const Layout&) const = default;
        };
        template<class Pool>
        static Layout Describe(const Pool& pool)
        {
            return {reinterpret_cast<uintptr_t>(pool.m_aStorage), reinterpret_cast<uintptr_t>(pool.m_aFlags),
                pool.m_nSize, pool.m_nStorageSize};
        }

        Layout layout{};
        int32_t scanned = 0;
        // An occupied slot always has the pool's free bit (0x80) cleared.
        static constexpr uint8_t Keep = 0xff;
        std::vector<uint8_t> excluded;

    public:
        static constexpr uint64_t RefreshMs = 500;
        static constexpr uint64_t StartMs = 64;
        static constexpr int32_t Slices = 16;
        static constexpr float Travel = 12.f;
        // A vehicle can cross the refresh threshold between samples. Cull
        // against the larger radius so this does not discard the entire scan.
        static constexpr float GuardTravel = 18.f;

        static constexpr bool RefreshDue(uint64_t age, float travelSquared)
        {
            return age >= RefreshMs || travelSquared > Travel * Travel;
        }

        static constexpr bool CanConsume(uint64_t age, float travelSquared)
        {
            return age <= RefreshMs + 100 && travelSquared <= GuardTravel * GuardTravel;
        }

        void Discard() { scanned = 0; }

        template<class Pool, class Distant>
        void Advance(Pool* pool, Distant&& distant)
        {
            if (!pool) return Discard();
            const auto current = Describe(*pool);
            if (!scanned || layout != current)
            {
                layout = current;
                scanned = 0;
                excluded.resize(layout.count);
            }
            const auto end = (std::min)(layout.count, scanned + (layout.count + Slices - 1) / Slices);
            for (; scanned < end; ++scanned)
            {
                const auto entity = pool->GetSlot(scanned);
                excluded[scanned] = entity && distant(reinterpret_cast<uintptr_t>(entity))
                    ? pool->m_aFlags[scanned] : Keep;
            }
        }

        // Preserve the native pool order. A recycled slot, a new occupant
        // or an unfinished tail gets the full live visit on publication.
        template<class Pool, class Visit>
        bool Consume(Pool* pool, Visit&& visit)
        {
            const int32_t count = pool && layout == Describe(*pool) ? scanned : 0;
            Discard();
            if (!pool) return false;
            for (int32_t i = 0; i < pool->m_nSize; ++i)
            {
                const auto entity = pool->GetSlot(i);
                if (entity && (i >= count || pool->m_aFlags[i] != excluded[i]))
                    visit(reinterpret_cast<uintptr_t>(entity));
            }
            return true;
        }
    };
}
