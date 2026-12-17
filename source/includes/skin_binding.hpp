#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <span>

namespace SceneSkin
{
    constexpr unsigned MaxBones = 192;

    // D3DCOLOR fetches BGRA bytes as RGBA. The weight and index
    // declarations are independent, including single-index rigid parts.
    inline void Decode(uint8_t (&weights)[4], uint8_t (&indices)[4],
        bool colorWeights, bool colorIndices, bool rigid)
    {
        if (colorIndices) std::swap(indices[0], indices[2]);
        if (rigid)
        {
            weights[0] = 255;
            weights[1] = weights[2] = weights[3] = 0;
        }
        else if (colorWeights) std::swap(weights[0], weights[2]);
    }

    inline bool Resolve(uint8_t (&bones)[4], const uint8_t (&weights)[4],
        const uint8_t (&indices)[4], std::span<const uint16_t> remap)
    {
        // dxrskin uses the bind position for totals below 1% of full
        // weight. Reject that mixed coordinate space for animated meshes.
        if (weights[0] + weights[1] + weights[2] + weights[3] < 3) return false;
        for (int j = 0; j < 4; ++j)
        {
            bones[j] = 0;
            if (!weights[j]) continue;
            const auto index = indices[j];
            if (!remap.empty() && index >= remap.size()) return false;
            const unsigned bone = remap.empty() ? index : remap[index];
            if (bone >= MaxBones) return false;
            bones[j] = static_cast<uint8_t>(bone);
        }
        return true;
    }

    // Reject uninitialised and stale world transforms before subtracting
    // the entity origin. A large translation can still be perfectly finite.
    inline bool UsableBone(const float (&world)[4][4], const float (&root)[3], bool vehicle)
    {
        float distance2 = 0.f;
        for (int i = 0; i < 3; ++i)
        {
            const float delta = world[3][i] - root[i];
            distance2 += delta * delta;
            const auto& row = world[i];
            const float length2 = row[0]*row[0] + row[1]*row[1] + row[2]*row[2];
            if (!(length2 > 1e-8f && length2 < 64.f)) return false;
        }
        const float reach = vehicle ? 36.f : 6.f;
        return distance2 <= reach * reach;
    }
}
