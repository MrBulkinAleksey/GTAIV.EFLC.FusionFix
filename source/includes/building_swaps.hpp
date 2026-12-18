#pragma once

#include <array>
#include <cstdint>
#include <unordered_set>

namespace GtaIV
{
    // CE SWAP_NEAREST_BUILDING_MODEL keeps the entity and changes its model
    // in place. The table signals changes only. Always collect the actual
    // model, transform and LOD from the live building pool.
    struct BuildingSwaps
    {
        struct Entry
        {
            uint32_t entity, active, original;
            bool operator==(const Entry&) const = default;
        };
        using Table = std::array<Entry,25>;
        static_assert(sizeof(Table) == 300);

        template<class Parent>
        bool Update(Table current, Parent parent)
        {
            for (auto& entry : current)
                if (!entry.entity) entry = {};
            if (current == entries) return false;
            entries = current;
            if (++revision == 0x80000000u) revision = 1;
            families.clear();
            for (const auto& entry : entries)
                if (entry.entity)
                {
                    families.insert(entry.entity);
                    if (const auto lod = parent(entry.entity)) families.insert(lod);
                }
            return true;
        }

        // Do not retain the old facade while the new LOD family uploads.
        // On reversal the original family regains its unswapped key.
        uint64_t Placement(uint32_t family) const
        {
            const uint64_t version = families.contains(family) ? revision : 0;
            return (1ull<<63) | (version<<32) | family;
        }

        uint32_t revision = 0;
    private:
        Table entries{};
        std::unordered_set<uint32_t> families;
    };
}
