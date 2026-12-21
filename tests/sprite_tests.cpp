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

TEST(perspective_sky_rays_keep_unit_depth_and_ignore_camera_translation)
{
    RS::FrameData frame{};
    RS::ViewSequence camera;
    CHECK(camera.Perspective(frame,65,1.6f,0.1f,500,1300,-900,26,38,-17));
    frame.Flags |= RS::ReflectionFlags::HistoryValid;
    CHECK(camera.Perspective(frame,65,1.6f,0.05f,800,1308,-902,29,38,-17));
    const auto& inv = frame.ClipToRelativeWorld;
    const auto& prev = frame.RelativeWorldToPreviousClip;
    CHECK(std::abs(prev[3][3]) > 0.1f);
    for (float x : {-0.95f, 0.f, 0.7f})
        for (float y : {-0.8f, 0.f, 0.99f})
        {
            // ViewRay uses homogeneous XYZ at clip depth zero. Project the
            // direction back with W=0, even when the eye moved several metres.
            float ray[3]{};
            for (int i=0; i<3; ++i)
                ray[i] = inv[i][0]*x + inv[i][1]*y + inv[i][3];
            const auto project = [&](int row)
            {
                return prev[row][0]*ray[0] + prev[row][1]*ray[1] + prev[row][2]*ray[2];
            };
            CHECK(std::abs(project(3) - 1.f) < 1e-5f);
            CHECK(std::abs(project(0) - x) < 1e-5f);
            CHECK(std::abs(project(1) - y) < 1e-5f);
        }
}

TEST(screen_contacts_recover_view_depth_from_inverse_projection_w)
{
    RS::FrameData frame{};
    RS::ViewSequence camera;
    CHECK(camera.Perspective(frame,73,1279.f/799.f,0.05f,800,1308,-902,29,38,-17));
    const auto& inv = frame.ClipToRelativeWorld;
    const auto& forward = frame.WorldToClip[3];
    for (float x : {-0.999f,0.f,0.87f})
        for (float y : {-0.78f,0.f,0.998f})
            for (float z : {0.01f,0.5f,0.98f,0.9999f})
            {
                auto unproject = [&](int row)
                {
                    return inv[row][0]*x + inv[row][1]*y + inv[row][2]*z + inv[row][3];
                };
                const float w = unproject(3);
                CHECK(w > 0.f);
                const float depth = 1.f / w;
                float projected = 0.f;
                for (int i = 0; i < 3; ++i) projected += forward[i] * (unproject(i) / w);
                CHECK(std::abs(projected - depth) < depth * 1e-5f);
            }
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
