#include "check.hpp"
#include "helper/dxrbuildplan.hpp"
#include "helper/dxremittercluster.hpp"
#include "renderer/acceleration.hpp"

namespace
{
    struct Mesh : DxrScene::PoseState
    {
        uint64_t updateScratchBytes = 257;
        Mesh()
        {
            bindPaletteBytes = 3*48;
            pose.resize(bindPaletteBytes);
            weightedBones[0] = 1u << 1;
        }
    };
    constexpr auto Update = RenderScene::GeometryFlags::Dynamic | RenderScene::GeometryFlags::VertexUpdate;
    constexpr RenderScene::Geometry A{1,3,3,Update,3}, B{2,3,3,Update,3};
    constexpr auto KeepAll = [](uint64_t) { return true; };
}

TEST(scene_world_slot_permutation_survives_actor_arrivals_and_departures)
{
    std::vector<uint32_t> order{0,3,1,2};
    std::vector<unsigned> keys{10,13,11,12};
    DxrScene::MoveWorldSlots(order,keys,1,3);
    CHECK(order.size() == 6 && order[0] == 0 && order[3] == 4 && order[4] == 5 && order[5] == 3);
    CHECK(keys.size() == 6 && keys[0] == 10 && keys[3] == 12 && keys[4] == 13 && keys[5] == 11);
    DxrScene::MoveWorldSlots(order,keys,3,0);
    CHECK(order.size() == 3 && order[0] == 1 && order[1] == 2 && order[2] == 0);
    CHECK(keys.size() == 3 && keys[0] == 12 && keys[1] == 13 && keys[2] == 11);
    for (unsigned oldCount = 0; oldCount <= 9; ++oldCount)
        for (unsigned current = 0; current <= 9; ++current)
        {
            std::vector<uint32_t> slots(oldCount+6), ids(oldCount+6);
            for (unsigned j = 0; j < 6; ++j)
            {
                slots[oldCount+j] = oldCount + 5-j;
                ids[oldCount+j] = 100+j;
            }
            DxrScene::MoveWorldSlots(slots,ids,oldCount,current);
            unsigned seen = 0;
            for (unsigned i = current; i < current+6; ++i)
            {
                CHECK(ids[i] >= 100 && ids[i] < 106);
                if (ids[i] < 100 || ids[i] >= 106) continue;
                seen |= 1u << (ids[i]-100);
                CHECK(slots[i] == current + 105-ids[i]);
                if (i >= oldCount && i < oldCount+6) CHECK(ids[i] == 100+i-oldCount);
            }
            CHECK(seen == 63u);
        }
}

TEST(scene_pose_batch_filters_before_sizing_gpu_buffers)
{
    Mesh a, b;
    auto unused = b.pose;
    unused[2*48] = 1;
    DxrScene::PosePlan<Mesh> plan;
    plan.Begin();
    plan.Queue(a,A,a.pose.data());
    plan.Queue(b,B,unused.data());
    plan.Prepare(true,KeepAll);
    CHECK(plan.unchanged == 1 && plan.unweighted == 1);
    CHECK(plan.jobs.empty() && !plan.uploadBytes && !plan.scratchBytes);

    plan.Begin();
    plan.Queue(b,B,unused.data());
    plan.Queue(a,A,unused.data());
    plan.Prepare(false,KeepAll,false);
    CHECK(plan.jobs.size() == 2 && plan.uploadBytes == 2*3*48);
    CHECK(plan.scratchBytes == 512+257);
}

TEST(scene_pose_batch_uses_final_write_and_drops_evicted_meshes)
{
    Mesh a, b;
    auto changed = a.pose;
    changed[48] = 1;
    DxrScene::PosePlan<Mesh> plan;
    plan.Begin();
    plan.Queue(a,A,changed.data());
    plan.Queue(b,B,changed.data());
    plan.Queue(a,A,a.pose.data());
    plan.Prepare(true,[](uint64_t id) { return id == A.Id; });
    CHECK(plan.replaced == 1 && plan.unchanged == 1 && plan.jobs.empty());

    plan.Begin();
    plan.Queue(a,A,a.pose.data());
    plan.Queue(b,B,b.pose.data());
    plan.Queue(b,B,changed.data());
    plan.Prepare(true,KeepAll);
    CHECK(plan.replaced == 1 && plan.jobs.size() == 1);
    if (!plan.jobs.empty())
        CHECK(plan.jobs[0].target == &b && plan.jobs[0].palette == changed.data());
    CHECK(plan.uploadBytes == 3*48 && plan.scratchBytes == 257);
}

TEST(scene_pose_batch_shares_only_identical_palette_bytes)
{
    Mesh a, b, c;
    auto first = a.pose;
    first[48] = 1;
    auto same = first;
    auto other = first;
    other.back() = 9;
    auto third = A;
    third.Id = 3;
    DxrScene::PosePlan<Mesh> plan;
    plan.Begin();
    plan.Queue(a,A,first.data());
    plan.Queue(b,B,same.data());
    plan.Queue(c,third,other.data());
    plan.Prepare(true,KeepAll);
    CHECK(plan.jobs.size() == 3 && plan.uploadBytes == 2*3*48);
    if (plan.jobs.size() == 3)
    {
        CHECK(plan.jobs[0].copy && !plan.jobs[1].copy && plan.jobs[2].copy);
        CHECK(plan.jobs[0].offset == 0 && plan.jobs[1].offset == 0 && plan.jobs[2].offset == 3*48);
        CHECK(plan.scratchBytes == 1024+257);
    }
}

TEST(scene_deformation_updates_do_not_use_the_bone_mask)
{
    Mesh a;
    a.deform = true;
    a.pose.resize(8*48);
    auto changed = a.pose;
    changed[7*48] = 1;
    auto g = A;
    g.Reserved = 8;
    g.Flags |= RenderScene::GeometryFlags::Deform;
    DxrScene::PosePlan<Mesh> plan;
    plan.Begin();
    plan.Queue(a,g,changed.data());
    plan.Prepare(true,KeepAll);
    CHECK(plan.jobs.size() == 1 && plan.uploadBytes == 8*48);
}

TEST(scene_top_plan_limits_the_exact_count_workaround_to_the_affected_adapter)
{
    using Plan = DxrScene::TopPlan;
    constexpr auto stable = Plan::SupportsStableTop(0x1002,0x7480,false);
    CHECK(!stable);
    CHECK(Plan::Capacity(17663,stable) == 17663);
    CHECK(Plan::SupportsStableTop(0x1002,0x7480,true));
    CHECK(Plan::SupportsStableTop(0x1002,0x15bf,false));
    CHECK(Plan::SupportsStableTop(0x10de,0x7480,false));
}

TEST(scene_top_plan_reserves_only_the_unpacked_world_tail)
{
    using Plan = DxrScene::TopPlan;
    CHECK(Plan::Capacity(0,true) == 0);
    CHECK(Plan::Capacity(511,true) == 511);
    CHECK(Plan::Capacity(513,false) == 513);
    CHECK(Plan::Capacity(513,true) == 640);
    CHECK(Plan::Capacity(640,true) == 640);
    CHECK(Plan::Capacity(641,true) == 768);
    CHECK(Plan::Capacity(RenderScene::MaxInstances-1,true) == RenderScene::MaxInstances);
    CHECK(Plan::Capacity(RenderScene::MaxInstances,true) == RenderScene::MaxInstances);
}

TEST(scene_top_plan_keeps_special_only_updates_out_of_compact_world)
{
    using Plan = DxrScene::TopPlan;
    const Plan special(false,2u|4u,0u);
    CHECK(special.build == (Plan::Panes | Plan::Emitters));
    CHECK(special.gather == special.build);
    CHECK(!special.Main(true) && special.Main(false));

    const Plan thin(false,8u,0u);
    CHECK(thin.Main(true) && thin.gather == (Plan::Panes | Plan::World));
    const Plan layer(false,16u,0u);
    CHECK(layer.Main(true) && layer.build == Plan::World);
    const Plan medium(false,Plan::MediumMask,0u);
    CHECK(medium.Main(true) && medium.build == Plan::World && medium.gather == Plan::World);
    const Plan reflector(false,Plan::ReflectorMask,0u);
    CHECK(reflector.Main(true) && reflector.build == Plan::World && reflector.gather == Plan::World);
}

TEST(scene_top_plan_keeps_descriptors_on_in_place_pose_refits)
{
    using Plan = DxrScene::TopPlan;
    const Plan pose(false,0u,1u|4u);
    CHECK(pose.Main(true) && !pose.gather);
    CHECK(pose.build == (Plan::World | Plan::Shadows | Plan::Emitters));
    const Plan mixed(false,4u,1u);
    CHECK(mixed.gather == Plan::Emitters && mixed.build == pose.build);
    const Plan reorder(true,0u,0u);
    CHECK(reorder.gather == (Plan::Panes | Plan::Emitters | Plan::Shadows | Plan::World));
    CHECK(reorder.build == reorder.gather);
}

TEST(scene_build_options_preserve_other_quality_bits)
{
    RenderScene::FrameData frame{};
    frame.Fx.Paint.DisabledQuality = 0x80000001u;
    RenderScene::AccelerationOptions options{};
    options.compactWorld = false;
    options.weightedPoses = false;
    options.Apply(frame);
    auto decoded = RenderScene::AccelerationOptions::Read(frame);
    CHECK(!decoded.compactWorld && !decoded.weightedPoses);
    CHECK(decoded.stableSlots && decoded.stableTop);
    RenderScene::AccelerationOptions{}.Apply(frame);
    CHECK(frame.Fx.Paint.DisabledQuality == 0x80000001u);
}

TEST(scene_pose_schedule_catches_missed_phases_and_rear_motion)
{
    constexpr RenderScene::PoseCadence cadence{32.f,55.f,0.12f,2,4,4};
    RenderScene::FrameData frame{};
    frame.WorldToClip[3][1] = 1;
    float transform[3][4]{};
    transform[1][3] = -40;
    frame.FrameIndex = 5;
    CHECK(RenderScene::PoseCadence{}.Due(frame,transform,0,4));
    CHECK(!cadence.Due(frame,transform,0,4));
    CHECK(cadence.Due(frame,transform,0,1));
    CHECK(cadence.Due(frame,transform,0,3)); // No packet on scheduled frame 4.
    transform[1][3] = 32;
    CHECK(cadence.Due(frame,transform,0,4));
    transform[1][3] = 40;
    CHECK(!cadence.Due(frame,transform,0,4));
    CHECK(cadence.Due(frame,transform,1,4));
    transform[1][3] = 60;
    frame.FrameIndex = 1;
    CHECK(cadence.Due(frame,transform,0,UINT32_MAX));
    frame.Flags = RenderScene::ReflectionFlags::ResetCache;
    CHECK(cadence.Due(frame,transform,0,0));
}

TEST(emitter_cluster_preserves_area_and_rejects_near_or_nonplanar_faces)
{
    struct Face
    {
        float p[3], u[3], v[3];
        float Area() const { return 0.5f; }
    };
    Face faces[] = {{{0,0,0},{1,0,0},{1,1,0}},{{0,0,0},{1,1,0},{0,1,0}}};
    struct { float p[3], u[3], v[3], gain, area, radius; } guide{};
    guide.gain = 1.f;
    CHECK(DxrScene::EmitterCluster(faces,2,1.f,guide) == 1);
    CHECK(DxrScene::EmitterCluster(faces,2,144.f,guide) == 2);
    CHECK(guide.area == 1.f && guide.radius < 0.f && guide.v[1] == 1.f);
    faces[1].v[2] = 0.2f;
    CHECK(DxrScene::EmitterCluster(faces,2,144.f,guide) == 1);
    faces[1].v[2] = 0.f;
    faces[1].p[0] = 8.f;
    CHECK(DxrScene::EmitterCluster(faces,2,144.f,guide) == 1);
}
