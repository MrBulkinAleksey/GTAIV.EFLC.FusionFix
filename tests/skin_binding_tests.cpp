#include "check.hpp"
#include "skin_binding.hpp"
#include "renderer/scene.hpp"
#include <limits>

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

TEST(skin_rigid_pickup_requires_one_identity_root_and_valid_indices)
{
    const uint16_t root[]{0}, other[]{1}, multiple[]{0,1};
    const float padding = std::numeric_limits<float>::quiet_NaN();
    float bind[4][4]{{1,0,0,padding},{0,1,0,padding},{0,0,1,padding},{0,0,0,padding}};
    CHECK(SceneSkin::RigidObjectRoot(1,root,bind));
    CHECK(!SceneSkin::RigidObjectRoot(2,root,bind));
    CHECK(!SceneSkin::RigidObjectRoot(1,{},bind));
    CHECK(!SceneSkin::RigidObjectRoot(1,other,bind));
    CHECK(!SceneSkin::RigidObjectRoot(1,multiple,bind));
    bind[3][0] = 0.1f;
    CHECK(!SceneSkin::RigidObjectRoot(1,root,bind));
    bind[3][0] = 0.f;
    bind[1][1] = padding;
    CHECK(!SceneSkin::RigidObjectRoot(1,root,bind));

    // Both meshes of the wall-mounted first-aid kit use D3DCOLOR.
    uint8_t weights[]{0,0,255,0}, indices[]{0,0,0,0}, bones[4]{};
    SceneSkin::Decode(weights,indices,true,true,false);
    CHECK(weights[0] == 255 && SceneSkin::Resolve(bones,weights,indices,root));
    CHECK(bones[0] == 0);
    indices[0] = 1;
    CHECK(!SceneSkin::Resolve(bones,weights,indices,root));
}

TEST(skin_vehicle_extras_preserve_the_host_visibility_state)
{
    const float root[]{ -908.22852f, 889.34064f, 13.30873f };
    float world[4][4]{};
    for (int i=0; i<3; ++i)
    {
        world[3][i] = root[i];
        world[i][3] = -431602080.f; // unused lane in the captured pose
    }
    CHECK(!SceneSkin::UsableBone(world,root,true));
    CHECK(SceneSkin::HiddenVehicleExtra("extra_5",world,root));
    CHECK(SceneSkin::HiddenVehicleExtra("extra_10",world,root));
    CHECK(!SceneSkin::HiddenVehicleExtra("chassis",world,root));
    CHECK(!SceneSkin::HiddenVehicleExtra("extra_",world,root));
    CHECK(!SceneSkin::HiddenVehicleExtra("extra_5_mount",world,root));
    world[3][0] = 0.f;
    CHECK(!SceneSkin::HiddenVehicleExtra("extra_5",world,root));
    world[3][0] = root[0];
    world[1][2] = 1.f;
    CHECK(!SceneSkin::HiddenVehicleExtra("extra_5",world,root));
    world[1][2] = 0.f;
    world[0][0] = world[1][1] = world[2][2] = 1.f;
    CHECK(SceneSkin::UsableBone(world,root,true));
    CHECK(!SceneSkin::HiddenVehicleExtra("extra_5",world,root));
}

TEST(skin_cache_keeps_room_for_streamed_attachments)
{
    SceneSkin::MeshUsage usage;
    usage.Add(96, false);
    CHECK(usage.Fits(16, true, 96, 16));
    CHECK(!usage.Fits(1, false, 96, 16));
    usage.Add(16, true);
    CHECK(!usage.Fits(1, true, 96, 16));
    usage.Remove(4, false);
    CHECK(usage.Fits(4, false, 96, 16));
    CHECK(usage.Fits(4, true, 96, 16));
    usage.Add(4, true);
    CHECK(!usage.Fits(1, false, 96, 16));
    usage.Remove(20, true);
    CHECK(usage.total == 92 && usage.actors == 0);
}

TEST(skin_cadence_keeps_one_wearer_in_phase)
{
    CHECK(SceneSkin::PosePhase(0x10000, 5) == SceneSkin::PosePhase(0x10000, 6));
    CHECK(SceneSkin::PosePhase(0, 5) == 5);
}

TEST(skin_crowd_admission_charges_actual_palettes_and_keeps_actors_whole)
{
    auto available = RenderScene::GeometryCapacity * 3 / 4;
    const auto record = sizeof(RenderScene::Geometry) + 80u * 48u;
    for (unsigned i = 0; i < 37; ++i)
        CHECK(SceneSkin::ReservePose(available, 4, record));
    CHECK(available == RenderScene::GeometryCapacity * 3 / 4 - 37 * 4 * record);
    available = 3 * record;
    CHECK(!SceneSkin::ReservePose(available, 4, record));
    CHECK(SceneSkin::ReservePose(available, 3, record));
    CHECK(available == 0);
}
