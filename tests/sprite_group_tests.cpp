#include "check.hpp"
#include "helper/dxrspritegroups.hpp"
#include <bit>
#include <limits>

namespace
{
    namespace Sprites = RenderScene::ReflectionSprites;
    using DxrReflections::SpriteGroups;
    using RenderScene::FrameData;
    using RenderScene::Sprite;

    uint64_t Members(const SpriteGroups& groups, unsigned i)
    {
        return groups.masks[i][0] | (uint64_t(groups.masks[i][1]) << 32);
    }

    // Independent check in double precision for a segment parallel to +Y.
    uint64_t Candidates(const SpriteGroups& groups, double x, double z, double endY)
    {
        uint64_t mask = 0;
        for (unsigned i=0; i<8; ++i)
        {
            const auto& s = groups.spheres[i];
            const double dx = s[0]-x, dz = s[2]-z;
            const double dy = s[1]-(std::clamp)(double(s[1]),0.,endY);
            if (dx*dx+dy*dy+dz*dz <= double(s[3])*s[3]) mask |= Members(groups,i);
        }
        return mask;
    }
}

TEST(sprite_groups_partition_all_slots_and_cover_actual_hit_extents)
{
    FrameData frame{};
    auto& fx = frame.Fx;
    uint64_t all = 0;
    for (unsigned id=0; id<64; ++id)
    {
        Sprite sprite{{float((id*17)%19),float((id*13)%23),float(id%7)},0.001f,{1,1,1},1};
        if (id%3 == 0) CHECK(Sprites::Add(frame,sprite,0,0,0.5f));
        else if (id%3 == 1) CHECK(Sprites::Add(frame,sprite,1,2));
        else CHECK(Sprites::Add(frame,sprite));
        all |= uint64_t{1} << id;
        CHECK(SpriteGroups::Enabled(fx) == (id >= 8));
        if (id < 8) continue;
        const auto groups = SpriteGroups::Build(fx);
        uint64_t seen = 0;
        for (unsigned i=0; i<8; ++i)
        {
            auto bits = Members(groups,i);
            CHECK((bits != 0) == (i <= id/8));
            CHECK(std::popcount(bits) <= 8 && !(bits & seen));
            seen |= bits;
            const auto& s = groups.spheres[i];
            for (; bits; bits &= bits-1)
            {
                const auto j = std::countr_zero(bits);
                double distance2 = 0;
                for (unsigned k=0; k<3; ++k)
                {
                    const double d = double(fx.Particle[j].Position[k])-s[k];
                    distance2 += d*d;
                }
                const double extent = j%3 == 0 ? 0.501 : j%3 == 1 ? 2.0 : std::sqrt(0.001);
                CHECK(std::sqrt(distance2)+extent <= s[3]+1e-5);
            }
        }
        CHECK(seen == all);
    }
    fx.DisabledOptimizations = RenderScene::PerfDisable::EmptySegments;
    CHECK(!SpriteGroups::Enabled(fx));
    fx.DisabledOptimizations = 0;
    fx.Particle[35].Position[0] = std::numeric_limits<float>::quiet_NaN();
    CHECK(SpriteGroups::Build(fx).spheres[0][3] < 0.f);
}

TEST(sprite_groups_reject_missed_clusters_and_keep_pulled_flashes)
{
    FrameData frame{};
    for (unsigned i=0; i<64; ++i)
    {
        const Sprite sprite{{float(i%8)*20,10,0},0.25f,{1,1,1},1};
        CHECK(Sprites::Add(frame,sprite,0,0,1));
    }
    auto groups = SpriteGroups::Build(frame.Fx);
    CHECK(Candidates(groups,0,0,8) == 0);
    CHECK(Candidates(groups,0,0,9) == 0x0101010101010101ull);
    CHECK(Candidates(groups,140,0,10) == 0x8080808080808080ull);
    CHECK(Candidates(groups,10,0,100) == 0);
    CHECK(Candidates(groups,0,10,100) == 0);
}
