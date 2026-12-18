#pragma once

#include <cstdint>

namespace GtaIV
{
    // Bound textures identify a plate even when a shared mesh shader
    // also draws the grille. The current vehicle can override the atlas.
    struct PlateBinding
    {
        uintptr_t base, letters, normal, specular;

        constexpr bool Matches(uintptr_t s0, uintptr_t s2, uintptr_t s4, uintptr_t s5, uintptr_t s6) const
        {
            if (!s0 || (!s5 && !s6)) return false;
            const bool background = base && s0 == base;
            const bool glyphs = letters && (s5 == letters || s6 == letters);
            if (background && glyphs) return true;
            // Accept a single overridden binding only when both remaining
            // maps identify the same backing material.
            const bool backing = normal && specular &&
                ((s2 == normal && s4 == specular) || (s4 == normal && s2 == specular));
            return backing && (glyphs || (background && s5 && s6 && s5 != s6));
        }
    };
}
