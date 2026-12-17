#include "check.hpp"
#include "skin_binding.hpp"

TEST(skin_decode_respects_independent_declarations)
{
    uint8_t weights[]{ 0, 0, 255, 0 }, indices[]{ 1, 0, 2, 0 };
    SceneSkin::Decode(weights, indices, true, false, false);
    CHECK(weights[0] == 255 && indices[0] == 1);
    SceneSkin::Decode(weights, indices, false, true, true);
    CHECK(weights[0] == 255 && weights[2] == 0 && indices[0] == 2);
}

TEST(skin_remap_rejects_partial_bindings_and_ignores_padding)
{
    uint8_t bones[4]{}, weights[]{ 255, 0, 0, 0 }, indices[]{ 1, 255, 255, 255 };
    const uint16_t remap[]{ 0, 191, 192 };
    CHECK(SceneSkin::Resolve(bones, weights, indices, remap));
    CHECK(bones[0] == 191 && bones[1] == 0);
    indices[0] = 2;
    CHECK(!SceneSkin::Resolve(bones, weights, indices, remap));
    indices[0] = 3;
    CHECK(!SceneSkin::Resolve(bones, weights, indices, remap));
    CHECK(SceneSkin::Resolve(bones, weights, indices, {}));
    weights[0] = 0;
    CHECK(!SceneSkin::Resolve(bones, weights, indices, {}));
}

TEST(skin_stale_world_matrices_cannot_stretch_vertices_to_origin)
{
    const float root[]{ -211.f, 228.f, 15.f };
    float world[4][4]{ {1}, {0,1}, {0,0,1}, {-211,228,16,1} };
    CHECK(SceneSkin::UsableBone(world, root, false));
    world[3][0] += 10.f;
    CHECK(!SceneSkin::UsableBone(world, root, false));
    CHECK(SceneSkin::UsableBone(world, root, true));
    world[3][0] = world[3][1] = world[3][2] = 0.f;
    CHECK(!SceneSkin::UsableBone(world, root, true));
    world[3][0] = -211.f;
    world[3][1] = 228.f;
    world[3][2] = 15.f;
    world[0][0] = 0.f;
    CHECK(!SceneSkin::UsableBone(world, root, false));
}
