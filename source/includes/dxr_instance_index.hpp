#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace DxrScene
{
    // Reusable scratch space. Insert in reverse order so equal keys are
    // visited in original packet order, even when other keys collide.
    class InstanceIndex
    {
        std::vector<size_t> heads, next;

    public:
        static constexpr size_t Missing = SIZE_MAX;

        static size_t Hash(uint64_t mesh, uint64_t owner, uint32_t part = 0, uint64_t pose = 0)
        {
            uint64_t x = mesh ^ (owner * 0x9e3779b97f4a7c15ull) ^
                (uint64_t(part) << 32) ^ (pose * 0xbf58476d1ce4e5b9ull);
            x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
            return size_t(x ^ (x >> 32));
        }

        void Reset(size_t count)
        {
            heads.assign(std::bit_ceil(count), Missing);
            next.resize(count);
        }

        void Insert(size_t hash, size_t index)
        {
            auto& first = heads[hash & (heads.size() - 1)];
            next[index] = first;
            first = index;
        }

        template<class Matches>
        size_t Find(size_t hash, bool consume, Matches matches)
        {
            auto* link = &heads[hash & (heads.size() - 1)];
            while (*link != Missing)
            {
                const auto index = *link;
                if (matches(index))
                {
                    if (consume) *link = next[index];
                    return index;
                }
                link = &next[index];
            }
            return Missing;
        }
    };
}
