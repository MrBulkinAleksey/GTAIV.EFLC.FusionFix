#pragma once
#include <array>
#include <initializer_list>

namespace GtaIV
{
    enum class MapLayout : unsigned char { Default, Normal, NormalSpec, Spec };

    // c219 IDs of FusionShaders world materials with verified BumpSampler
    // and SpecSampler bindings. Terrain can use both slots for colour.
    inline constexpr auto WorldLayouts = []
    {
        std::array<MapLayout,600> layouts{};
        for (auto id : {125,134,135,136,290,292,293,298,299,300,301,303,304,310,311,312,
            313,315,316,321,322,323,324,326,327,332,333,334,335,337,338,343,344,345,
            425,427,428,434,435,436,448,450,451,456,457,458,459,461,462,467,468,469})
            layouts[id] = MapLayout::Normal;
        for (auto id : {346,348,349,354,355,356,357,359,360,366,367,368,369,371,372,377,378,379,
            382,383,390,393,394,401,402,404,405,410,411,412,413,415,416,422,423,424,437,439,440,445,446,447})
            layouts[id] = MapLayout::NormalSpec;
        for (auto id : {555,557,558,563,564,565,566,568,569,574,575,576,
            577,579,580,585,586,587,588,590,591,596,597,598})
            layouts[id] = MapLayout::Spec;
        return layouts;
    }();

    constexpr MapLayout MaterialLayout(unsigned id)
    {
        return id < WorldLayouts.size() ? WorldLayouts[id] : MapLayout::Default;
    }

    constexpr std::array<float,2> MaterialBias(unsigned id, float colour)
    {
        const auto layout = MaterialLayout(id);
        const float spec = colour < -1.0f ? -0.5f : colour * 0.5f;
        switch (layout)
        {
        case MapLayout::Normal: return {0.f,colour};
        case MapLayout::NormalSpec: return {0.f,spec};
        case MapLayout::Spec: return {spec,colour};
        default: return {colour,colour};
        }
    }
}
