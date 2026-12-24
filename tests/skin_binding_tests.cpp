#include "check.hpp"
#include "skin_binding.hpp"
#include "renderer/scene.hpp"
#include <limits>

TEST(reflected_pose_requests_keep_the_first_eight_live_handles_and_expire)
{
    SceneSkin::ReflectedPoses poses;
    poses.collected = 1000;
    poses.Add(0,1);
    poses.Add(42,-1);
    poses.Add(43,0x180);
    CHECK(poses.count == 0);
    for (int i = 0; i < 10; ++i) poses.Add(100 + i,(i << 8) | 3);
    CHECK(poses.count == 8);
    CHECK(poses.Find(100,1000) == 3);
    CHECK(poses.Find(107,1250) == 0x703);
    CHECK(poses.Find(108,1050) == -1);
    CHECK(poses.Find(100,1251) == -1);
    CHECK(poses.Find(100,999) == -1);
}

TEST(rigid_attachments_use_only_accepted_bones_from_the_current_sample)
{
    SceneSkin::AttachmentPose pose{};
    CHECK(!pose.Anchor(0));
    SceneSkin::WorldMatrix world[3]{};
    pose.world = {world,3};
    pose.rejected[1] = true;
    CHECK(pose.Anchor(0) == &world[0]);
    CHECK(!pose.Anchor(1));
    CHECK(pose.Anchor(2) == &world[2]);
    CHECK(!pose.Anchor(3));
    CHECK(!pose.Anchor(UINT32_MAX));
    pose.world = {world,1};
    CHECK(!pose.Anchor(2));
}

TEST(skin_required_palette_extent_ignores_unused_lanes_and_preserves_sparse_bones)
{
    SceneSkin::BoneMask used;
    uint8_t required = 0;
    uint8_t weights[]{255,0,0,0}, bones[]{0,255,255,255};
    CHECK(SceneSkin::IncludeBones(used,required,weights,bones));
    CHECK(required == 1 && used.count() == 1 && used[0]);
    weights[1] = 10;
    bones[1] = SceneSkin::MaxBones - 1;
    CHECK(SceneSkin::IncludeBones(used,required,weights,bones));
    CHECK(required == SceneSkin::MaxBones && used[required-1]);
    bones[1] = 3;
    CHECK(SceneSkin::IncludeBones(used,required,weights,bones));
    CHECK(required == SceneSkin::MaxBones && used.count() == 3 && used[3]);
    bones[1] = SceneSkin::MaxBones;
    CHECK(!SceneSkin::IncludeBones(used,required,weights,bones));
    weights[0] = weights[1] = 0;
    CHECK(!SceneSkin::IncludeBones(used,required,weights,bones));
}

TEST(draw_indices_preserve_faces_and_visit_only_used_vertices_once)
{
    uint16_t ids[]{4,1,3,3,1,0};
    uint32_t triangles[6]{};
    uint8_t used[]{1,1,1,1,1,1};
    CHECK(SceneSkin::ExpandDrawIndices(ids,triangles,used) == 4);
    const uint32_t faces[]{4,1,3,3,1,0};
    CHECK(std::ranges::equal(triangles,faces));
    CHECK(ids[0] == 4 && ids[1] == 1 && ids[2] == 3 && ids[3] == 0);
    CHECK(used[0] && used[1] && !used[2] && used[3] && used[4] && !used[5]);

    uint16_t invalid[]{1,1,6};
    CHECK(SceneSkin::ExpandDrawIndices(invalid,{triangles,3},used) == 0);
    CHECK(SceneSkin::ExpandDrawIndices({ids,2},{triangles,2},used) == 0);
    CHECK(SceneSkin::ExpandDrawIndices(ids,{triangles,3},used) == 0);
}

TEST(skin_gather_strided_positions_checks_the_whole_range)
{
    unsigned char records[2 * 0xE0]{};
    const SceneSkin::Float3 first{1.f,-2.f,3.f}, last{-4.f,5.f,6.f};
    std::memcpy(records + 0x60,first.data(),12);
    std::memcpy(records + 0xE0 + 0x60,last.data(),12);
    const auto base = reinterpret_cast<uintptr_t>(records);
    SceneSkin::Float3 out[2]{};
    CHECK(SceneSkin::GatherPositions(out,base,0x60,0xE0,2));
    CHECK(out[0] == first && out[1] == last);

    std::memcpy(records + 7,last.data(),12);
    std::memcpy(records + 27,first.data(),12);
    CHECK(SceneSkin::GatherPositions(out,base,7,20,2));
    CHECK(out[0] == last && out[1] == first);
    CHECK(!SceneSkin::GatherPositions(out,base,9,20,2));
    CHECK(!SceneSkin::GatherPositions(out,base,0,20,0));
    CHECK(!SceneSkin::GatherPositions(out,UINTPTR_MAX-24,0,20,2));
    CHECK(out[0] == last && out[1] == first);
}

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

TEST(vehicle_chassis_accepts_both_pose_layouts_and_ignores_padding)
{
    const float padding = std::numeric_limits<float>::quiet_NaN();
    float raw[4][4]{{0,1,0,padding},{-1,0,0,padding},{0,0,1,padding},{12,17,-4,padding}};
    float compact[4][3]{{0,1,0},{-1,0,0},{0,0,1},{12,17,-4}};
    CHECK(SceneSkin::RigidChassis(raw));
    CHECK(SceneSkin::RigidChassis(compact));
    raw[3][0] = padding;
    CHECK(!SceneSkin::RigidChassis(raw));
    raw[3][0] = 12.f;
    raw[0][2] = padding;
    CHECK(!SceneSkin::RigidChassis(raw));
    compact[1][0] = -0.75f;
    CHECK(!SceneSkin::RigidChassis(compact));
    compact[1][0] = 0.f;
    compact[1][1] = 1.f;
    CHECK(!SceneSkin::RigidChassis(compact));
}

TEST(wheel_layout_retries_partial_reads_and_invalidates_replaced_skeletons)
{
    SceneSkin::WheelLayout layout;
    SceneSkin::WheelLayout::Source source{1,2,0x20000,4};
    const char* names[]{"chassis_", "wheel_lf", nullptr, "wheel_rr"};
    uintptr_t unavailable = reinterpret_cast<uintptr_t>(names[3]);
    unsigned reads = 0;
    const auto copy = [&](void* out, uintptr_t address, size_t size) {
        ++reads;
        if (address == unavailable) return false;
        if (size == sizeof(uintptr_t) && address >= source.bones && address-source.bones < 4*0xE0)
        {
            const auto offset = address-source.bones;
            if (offset % 0xE0) return false;
            const auto name = reinterpret_cast<uintptr_t>(names[offset/0xE0]);
            std::memcpy(out,&name,size);
            return true;
        }
        for (auto* name : names)
            if (name && address == reinterpret_cast<uintptr_t>(name) && size == 8)
            {
                std::memcpy(out,name,size);
                return true;
            }
        return false;
    };
    CHECK(layout.Resolve(source,copy));
    CHECK(layout.wheels.size() == 1 && layout.wheels[0].boneIndex == 1);
    unavailable = source.bones + 0xE0;
    CHECK(layout.Resolve(source,copy));
    CHECK(layout.wheels.size() == 1 && layout.wheels[0].boneIndex == 3);
    unavailable = 0;
    CHECK(layout.Resolve(source,copy));
    CHECK(layout.wheels.size() == 2 && layout.wheels[0].front && !layout.wheels[0].right &&
          !layout.wheels[1].front && layout.wheels[1].right);
    reads = 0;
    CHECK(layout.Resolve(source,copy) && reads == 0);
    ++source.skeletonData;
    names[1] = "chassis_";
    CHECK(layout.Resolve(source,copy) && layout.wheels.size() == 1 && layout.wheels[0].boneIndex == 3);
    source.bones += 0x1000;
    names[2] = "wheel_rf";
    CHECK(layout.Resolve(source,copy) && layout.wheels.size() == 2 && layout.wheels[0].right);
    source.count = 2;
    CHECK(layout.Resolve(source,copy) && layout.wheels.empty());
    reads = 0;
    CHECK(layout.Resolve(source,copy) && reads == 0);
    source.bones = UINTPTR_MAX - 32;
    CHECK(!layout.Resolve(source,copy) && reads == 0);
}

TEST(vehicle_wheels_follow_the_rendered_chassis_without_losing_local_motion)
{
    // Sampled chassis yawed 90 degrees, rendered one rolled 90 degrees.
    const SceneSkin::WorldMatrix root{{0,1,0},{-1,0,0},{0,0,1},{2048,-1024,64}};
    const float placement[3][4]{{1,0,0,100},{0,0,-1,50},{0,1,0,8}};
    const SceneSkin::ChassisTransform frame(root,placement);
    SceneSkin::WorldMatrix bone{{0,1,0},{0,0,1},{1,0,0},{2049.5f,-1023.25f,63.75f}};
    float wheel[3][4]{};
    CHECK(frame.Wheel(bone,0.25f,0.375f,wheel));
    CHECK(wheel[0][3] == 100.75f && wheel[1][3] == 50.25f && wheel[2][3] == 6.5f);
    CHECK(wheel[0][0] == 0.25f && wheel[1][1] == -0.375f && wheel[2][2] == -0.375f);
    // A mirrored axle on the other side has its own suspension and scale.
    bone[0][1] = -1.f;
    bone[3][1] = -1024.75f;
    bone[3][2] += 0.125f;
    CHECK(frame.Wheel(bone,1.f,1.f,wheel));
    CHECK(wheel[0][0] == -1.f && wheel[0][3] == 99.25f && wheel[1][3] == 50.125f);
    CHECK(!frame.Wheel(root,1.f,1.f,wheel));
    bone[3][0] += 50.f;
    CHECK(!frame.Wheel(bone,1.f,1.f,wheel));
    bone[3][0] = std::numeric_limits<float>::quiet_NaN();
    CHECK(!frame.Wheel(bone,1.f,1.f,wheel));
}

TEST(wheel_proxy_keeps_contact_at_every_spin_angle_on_a_banked_turn)
{
    const float chassis[3][4]{{1,0,0,0},{0,0.8f,-0.6f,0},{0,0.6f,0.8f,0}};
    // Steer the axle in the banked chassis plane. Test both handednesses.
    const float axle[]{0.8f,0.48f,0.36f}, forward[]{-0.6f,0.64f,0.48f};
    for (float side : {-1.f,1.f})
        for (int angle = 0; angle < 360; ++angle)
        {
            const float a = angle*0.01745329252f;
            const float s = std::sin(a), c = std::cos(a);
            float wheel[3][4];
            for (int i = 0; i < 3; ++i)
            {
                wheel[i][0] = side*0.25f*axle[i];
                wheel[i][1] = 0.3f*(c*forward[i]+s*chassis[i][2]);
                wheel[i][2] = 0.3f*(c*chassis[i][2]-s*forward[i]);
                wheel[i][3] = 10.f+i;
            }
            SceneSkin::AlignWheelProxy(wheel,chassis);
            for (int i = 0; i < 3; ++i)
            {
                CHECK(wheel[i][0] == side*0.25f*axle[i] && wheel[i][3] == 10.f+i);
                CHECK(std::abs(wheel[i][1]-0.3f*forward[i]) < 1e-6f);
                CHECK(std::abs(wheel[i][2]-0.3f*chassis[i][2]) < 1e-6f);
            }
        }
    float vertical[3][4]{{0,1,0,0},{-0.6f,0,0.8f,0},{0.8f,0,0.6f,0}};
    SceneSkin::AlignWheelProxy(vertical,chassis);
    CHECK(vertical[0][1] == 1.f && vertical[1][2] == 0.8f && vertical[2][2] == 0.6f);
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
    unsigned reads = 0;
    const auto hidden = [&](const char* name, bool knownWindow = false) {
        return SceneSkin::HiddenVehiclePart(world,root,knownWindow,SceneSkin::UsableBone(world,root,true),
            [&](char* out, size_t size) {
                ++reads;
                if (!name || std::strlen(name) > size) return false;
                std::memcpy(out,name,std::strlen(name));
                return true;
            });
    };
    CHECK(!SceneSkin::UsableBone(world,root,true));
    CHECK(hidden("extra_5"));
    CHECK(hidden("extra_10"));
    world[3][2] = root[2] + 0.85f;
    CHECK(hidden("extra_2"));
    world[3][2] = root[2];
    CHECK(!hidden("chassis"));
    CHECK(!hidden("extra_"));
    CHECK(!hidden("extra_5_mount"));
    CHECK(!hidden("window_lf"));
    reads = 0;
    world[3][0] = 0.f;
    CHECK(!hidden("extra_5"));
    world[3][0] = root[0];
    world[1][2] = 1.f;
    CHECK(!hidden("extra_5"));
    world[1][2] = 0.f;
    world[0][0] = world[1][1] = world[2][2] = 1.f;
    CHECK(SceneSkin::UsableBone(world,root,true));
    CHECK(!hidden("extra_5"));
    CHECK(reads == 0);
    world[3][0] = world[3][1] = world[3][2] = 0.f;
    CHECK(hidden(nullptr,true));
    CHECK(reads == 0);
    CHECK(hidden("windscreen_r"));
    CHECK(hidden("window_rf"));
    CHECK(!hidden("extra_5"));
    CHECK(!hidden(nullptr));
    CHECK(reads == 4);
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
