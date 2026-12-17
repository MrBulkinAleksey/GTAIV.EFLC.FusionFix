#pragma once

#include "renderer/emission.hpp"
#include <bit>
#include <cstring>

namespace DxrScene
{
    // A row may span several draws. Hash each material independently so
    // changing submission order preserves the multiset, including duplicates.
    struct EmitterKey
    {
        uint64_t materials = 0;
        uint32_t owner = 0, count = 0;
        bool fallback = false;

        void Merge(const EmitterKey& other)
        {
            if (!other.count) return;
            if (!count) owner = other.owner;
            else if (owner != other.owner) owner = 0; // mixed owners cannot reuse history
            count += other.count;
            materials += other.materials;
            fallback |= other.fallback;
        }

        void Add(const RenderScene::Instance& instance, uint32_t textureVersion)
        {
            uint64_t hash = instance.Id;
            const auto fold = [&](uint32_t word) { hash = (hash ^ word) * 1099511628211ull; };
            fold(instance.Reserved);
            fold(instance.Flags & 0x00ffffffu);
            fold(instance.MaterialSlots & 0xffffu); // Controlled emission bypasses UV animation rows.
            fold(instance.DiffuseTextureSlot);
            fold(textureVersion);
            // Mix before adding to avoid cancellation across different slots.
            hash ^= hash >> 30;
            hash *= 0xbf58476d1ce4e5b9ull;
            hash ^= hash >> 27;
            hash *= 0x94d049bb133111ebull;
            hash ^= hash >> 31;
            Merge({hash,instance.Owner,1,std::bit_cast<float>(instance.Reserved) < 0.f});
        }

        bool operator==(const EmitterKey&) const = default;
    };

    using EmitterKeys = std::array<EmitterKey,RenderScene::EmissionControl::Rows>;

    class EmissionControls
    {
        EmitterKeys fixed{}, moving{};
    public:
        void Begin(bool reuseStatic)
        {
            if (!reuseStatic) fixed = {};
            moving = {};
        }

        void Add(const RenderScene::Instance& instance, uint32_t textureVersion, bool dynamic)
        {
            const auto row = RenderScene::EmissionControl::Row(instance);
            if (row) (dynamic ? moving : fixed)[row-1].Add(instance,textureVersion);
        }

        EmitterKey Key(size_t i) const
        {
            auto result = fixed[i];
            result.Merge(moving[i]);
            return result;
        }
    };

    struct EmissionRow : EmitterKey
    {
        float values[RenderScene::EmissionControl::Channels+1]{};
    };
    using EmissionRows = std::array<EmissionRow,RenderScene::EmissionControl::Rows>;
    using EmissionMap = uint32_t[RenderScene::EmissionControl::Rows];

    // Limit lookups to candidates with matching owner hashes. Include all
    // collisions, including repeated identical rows, in the uniqueness test.
    struct EmissionIndex
    {
        static constexpr auto Rows = RenderScene::EmissionControl::Rows;
        static_assert(Rows == 64);
        uint64_t buckets[Rows]{};

        static uint32_t Bucket(uint32_t owner) { return (owner * 2654435761u) >> 26; }

        void Insert(uint32_t i, uint32_t owner)
        {
            if (owner) buckets[Bucket(owner)] |= uint64_t{1} << i;
        }

        uint32_t Unique(const EmissionRows& rows, const EmitterKey& key) const
        {
            uint32_t match = Rows;
            for (auto mask = buckets[Bucket(key.owner)]; mask; mask &= mask-1)
            {
                const auto j = uint32_t(std::countr_zero(mask));
                if (!(key == rows[j])) continue;
                if (match != Rows) return Rows;
                match = j;
            }
            return match;
        }
    };

    // Compare the actual rendered frames. Mapping high half = previous
    // one-based row, low half = channels whose radiance changed.
    inline void MapEmissionControls(const EmissionControls& controls, const RenderScene::Effects& fx,
        bool valid, EmissionRows& previous, EmissionMap& mapping)
    {
        namespace C = RenderScene::EmissionControl;
        EmissionRows current{};
        EmissionIndex before, after;
        for (uint32_t i=0; i<C::Rows; ++i)
        {
            mapping[i] = 0;
            auto& row = current[i];
            static_cast<EmitterKey&>(row) = controls.Key(i);
            before.Insert(i,previous[i].owner);
            after.Insert(i,row.owner);
            if (!row.owner) continue;
            std::memcpy(row.values,fx.Dimmers[i],sizeof(row.values));
        }
        if (valid)
        {
            for (uint32_t i=0; i<C::Rows; ++i)
            {
                const auto& row = current[i];
                if (!row.owner) continue;
                const auto j = before.Unique(previous,row);
                if (j == C::Rows || after.Unique(current,row) != i) continue;
                const auto& old = previous[j];
                if (row.fallback && old.values[C::Channels] != row.values[C::Channels]) continue;
                uint32_t changed = 0;
                for (uint32_t c=0; c<C::Channels; ++c)
                    if (row.values[c] != old.values[c]) changed |= 1u << c;
                mapping[i] = ((j+1u) << 16) | changed;
            }
        }
        previous = current;
    }
}
