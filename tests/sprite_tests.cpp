#include "check.hpp"
#include "renderer/sprites.hpp"
#include "renderer/view.hpp"
#include <limits>

namespace RS = RenderScene;
namespace Sprites = RS::ReflectionSprites;

TEST(reflection_sprite_slots_reject_invalid_data_and_reset_shape)
{
    RS::FrameData frame{};
    auto& fx = frame.Fx;
    RS::Sprite source{{1,2,3},1,{1,2,3},1};
    CHECK(Sprites::Add(frame,source,0,0,0.2f));
    CHECK(fx.ParticleShape[0][2] == 0.2f);
    CHECK(!Sprites::Add(frame,source,1,0));
    CHECK(!Sprites::Add(frame,source,1,1,0.2f));
    source.Opacity = -0.5f;
    CHECK(!Sprites::Add(frame,source,0,0,0.2f));
    CHECK(fx.Particles == 1);
    Sprites::Clear(frame);
    CHECK(Sprites::Add(frame,source,0.5f,0.25f));
    CHECK(fx.ParticleShape[0][0] == 0.5f && fx.ParticleShape[0][1] == 0.25f);
    CHECK(!fx.ParticleShape[0][2] && fx.Particle[0].Opacity == -0.5f);
    for (unsigned i=1; i<64; ++i) CHECK(Sprites::Add(frame,source));
    CHECK(!Sprites::Add(frame,source) && fx.Particles == 64);
    Sprites::Clear(frame);
    source.Radius = std::numeric_limits<float>::quiet_NaN();
    CHECK(!Sprites::Add(frame,source) && !Sprites::AddDistant(frame,source));
    CHECK(fx.Particles == 0 && fx.Distant == 0);
}

TEST(distant_sprite_masks_wrap_and_follow_camera_translation)
{
    RS::FrameData frame{};
    RS::ViewSequence camera;
    CHECK(camera.Perspective(frame,45,1,0.1f,500,0,0,0,0,0));
    RS::Sprite source{{60,0,0},1,{1,1,1},1};
    auto& sectors = frame.Fx.Sectors;
    CHECK(Sprites::AddDistant(frame,source));
    CHECK(sectors[63][0] == 1 && sectors[0][0] == 1 && !sectors[32][0]);
    RS::ViewAdjustments move{};
    move.right = 100;
    CHECK(camera.Apply(frame,move));
    CHECK(sectors[31][0] == 1 && sectors[32][0] == 1 && !sectors[0][0]);
    move.right = -40;
    CHECK(camera.Apply(frame,move));
    for (const auto& sector : sectors) CHECK(sector[0] == 1);
}

TEST(distant_sprite_masks_cover_displaced_rays_and_all_four_words)
{
    RS::FrameData frame{};
    RS::Sprite source{{400,0,0},1,{1,1,1},1};
    for (unsigned i=0; i<128; ++i) CHECK(Sprites::AddDistant(frame,source,(i & 1u) != 0));
    CHECK(!Sprites::AddDistant(frame,source) && frame.Fx.Distant == 128);
    auto& sectors = frame.Fx.Sectors;
    for (unsigned word=0; word<4; ++word)
    {
        CHECK(frame.SecondaryDistant[word] == 0xaaaaaaaau);
        CHECK(sectors[63][word] == 0xffffffffu && sectors[0][word] == 0xffffffffu);
        CHECK(!sectors[1][word] && !sectors[62][word]);
    }
    Sprites::Clear(frame);
    for (const auto& sector : sectors) for (auto mask : sector) CHECK(!mask);
    for (auto mask : frame.SecondaryDistant) CHECK(!mask);
    // A ray starting near the edge of the 25 m disc can cross a much
    // wider set of sectors than one launched at the camera.
    source.Position[0] = 56;
    source.Radius = 14;
    CHECK(Sprites::AddDistant(frame,source));
    CHECK(sectors[7][0] == 1 && sectors[56][0] == 1);
}
