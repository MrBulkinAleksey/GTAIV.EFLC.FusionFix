#include "check.hpp"
#include <limits>
#include "helper/dxrbuildplan.hpp"
#include "helper/dxremittercluster.hpp"
#include "renderer/acceleration.hpp"
#include "renderer/trace_startup.hpp"

TEST(scene_trace_build_prefers_the_requested_order_and_preserves_driver_overrides)
{
    using V = RenderScene::TraceVariant;
    RenderScene::TracePlan plan;
    CHECK(plan.Select(false,false,true,false) == V::Sorted);
    CHECK(plan.Select(false,false,false,true) == V::Original);
    CHECK(plan.Select(true,false,true,false) == V::Direct);
    CHECK(plan.Select(true,false,false,false) == V::Direct);
    CHECK(plan.Select(true,true,true,false) == V::Compact);
    CHECK(plan.Select(false,true,true,false) == V::Compact);
}

TEST(scene_trace_build_reuses_a_working_order_before_reducing_quality)
{
    using V = RenderScene::TraceVariant;
    RenderScene::TracePlan plan;
    plan.sortedFailed = true;
    CHECK(plan.Select(false,false,true,false) == V::Original);
    plan.unsortedFailed = true;
    CHECK(plan.Select(false,false,true,false) == V::Compact);

    plan = {};
    plan.unsortedFailed = true;
    CHECK(plan.Select(true,false,true,false) == V::Compact);
    CHECK(plan.Select(false,false,false,true) == V::Sorted);
    CHECK(plan.Select(false,false,true,true) == V::Sorted);
}

TEST(scene_abort_during_full_trace_build_allows_one_compact_start)
{
    RenderScene::TraceStartup state{};
    CHECK(!state.RetryCompact(3u,false));
    {
        RenderScene::TraceBuildScope build(&state);
        CHECK(state.RetryCompact(3u,false));
        CHECK(!state.RetryCompact(3u,true));
        CHECK(!state.RetryCompact(0u,false));
        CHECK(!state.RetryCompact(1460u,false));
        state.compact = 1u;
        CHECK(!state.RetryCompact(3u,false));
    }
    CHECK(state.building == 0u);
}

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

TEST(scene_metadata_reuses_only_the_current_descriptor_transform_comparison)
{
    using DxrScene::InstanceMeta;
    const InstanceMeta old{};
    CHECK(!old.Changed(old,false));
    CHECK(old.Changed(old,true));
    for (size_t byte = 0; byte < sizeof(old); ++byte)
    {
        InstanceMeta row{};
        reinterpret_cast<unsigned char*>(&row)[byte] = 1;
        const bool inMatrix = byte >= DxrScene::MetaCurrent && byte < DxrScene::MetaHistoryOwner;
        CHECK(row.Changed(old,inMatrix));
        CHECK(row.Changed(old,false) == !inMatrix);
    }
}

TEST(scene_metadata_updates_distinguish_changed_and_bridged_rows)
{
    for (bool sparse : {false,true})
    {
        DxrScene::MetadataUpdates updates;
        CHECK(updates.begin() == updates.end() && !updates.changed);
        for (auto row : {4u,5u,38u,72u}) updates.Mark(row,sparse);
        CHECK(updates.changed == 4);
        CHECK(updates.copies == (sparse ? 2u : 1u));
        CHECK(updates.ranges[0].start == 4);
        CHECK(updates.ranges[0].end == (sparse ? 39u : 73u));
        unsigned copied = 0;
        for (const auto& range : updates) copied += range.end - range.start;
        CHECK(copied - updates.changed == (sparse ? 32u : 65u));
    }
}

TEST(scene_metadata_copy_budget_preserves_large_gaps_after_fragmentation)
{
    DxrScene::MetadataUpdates updates;
    for (uint32_t i = 0; i < updates.MaxCopies; ++i) updates.Mark(i*50u,true);
    const uint32_t last = (updates.MaxCopies-1)*50u;
    updates.Mark(last+40,true); // Bridge the new, smaller hole.
    CHECK(updates.copies == updates.MaxCopies);
    CHECK(updates.ranges[updates.copies-1].end == last+41);
    updates.Mark(30000,true); // Bridge an earlier hole instead.
    CHECK(updates.copies == updates.MaxCopies);
    CHECK(updates.changed == updates.MaxCopies+2);
    CHECK(updates.ranges[0].end == 51);
    CHECK(updates.ranges[updates.copies-1].start == 30000);
    uint32_t copied = 0, end = 0;
    for (const auto& range : updates)
    {
        CHECK(range.start >= end && range.end > range.start);
        copied += range.end - range.start;
        end = range.end;
    }
    CHECK(copied == updates.changed+39+49);
    CHECK(end == 30001);
}

TEST(scene_static_tail_comparison_is_lazy_and_caches_mismatches_too)
{
    for (bool same : {false,true})
    {
        DxrScene::StaticTailMatch tail;
        unsigned calls = 0;
        auto compare = [&] { ++calls; return same; };
        CHECK(!tail.checked);
        CHECK(tail.Matches(compare) == same);
        CHECK(tail.Matches(compare) == same);
        CHECK(calls == 1);
    }
}

TEST(scene_descriptor_lookups_follow_input_indices_and_expire_between_packets)
{
    DxrScene::DescriptorMeshes<int> meshes;
    int data[4]{};
    unsigned calls = 0;
    bool gap = false;
    auto resolve = [&](uint32_t i) { ++calls; return gap && i == 1 ? nullptr : data + i; };

    meshes.BeginPacket(3);
    CHECK(meshes.Dense(resolve));
    for (uint32_t i : {2u,0u,1u}) CHECK(meshes.Get(i,resolve) == data + i);
    CHECK(calls == 3);
    CHECK(meshes.Get(3,resolve) == data + 3 && calls == 4);
    CHECK(meshes.Moving(0) == data && meshes.Moving(2) == data + 2);

    gap = true;
    meshes.BeginPacket(3);
    CHECK(!meshes.Dense(resolve));
    CHECK(!meshes.Dense(resolve));
    CHECK(!meshes.Get(1,resolve) && calls == 6);
    CHECK(meshes.Get(2,resolve) == data + 2 && calls == 7);
    CHECK(!meshes.Moving(1) && meshes.Moving(2) == data + 2);

    gap = false;
    meshes.BeginPacket(0);
    CHECK(meshes.Dense(resolve));
    CHECK(meshes.Get(1,resolve) == data + 1 && calls == 8);
}

TEST(scene_static_mesh_cache_checks_the_full_id_and_expires_before_replacement)
{
    DxrScene::StaticMeshCache<int> cache;
    int a{}, b{};
    unsigned calls = 0;
    auto first = [&] { ++calls; return &a; };
    auto second = [&] { ++calls; return &b; };

    // Force both IDs into the same slot, including a zero ID.
    cache.BeginPacket(1);
    CHECK(cache.Find(0,first) == &a);
    CHECK(cache.Find(0,first) == &a && calls == 1);
    CHECK(cache.Find(1ull << 32,second) == &b && calls == 2);
    CHECK(cache.Find(0,first) == &a && calls == 3);
    CHECK(cache.hits == 1 && cache.requests == 4);

    cache.BeginPacket(1);
    CHECK(cache.Find(0,second) == &b && calls == 4);
    cache.BeginPacket(32768);
    CHECK(!cache.Find(0,[]() -> int* { return nullptr; }));
    CHECK(cache.Find(0,first) == &a && calls == 5);
}

TEST(scene_moving_bounds_follow_the_selected_page_without_a_density_probe)
{
    DxrScene::DescriptorMeshes<int> meshes;
    int base{}, page{};
    int* chosen[] = {&page,nullptr,&base};
    auto resolve = [&](uint32_t i) { return chosen[i]; };

    meshes.BeginPacket(3);
    for (uint32_t i : {2u,0u,1u}) CHECK(meshes.Get(i,resolve) == chosen[i]);
    const auto& scene = meshes;
    CHECK(scene.Moving(0) == &page);
    CHECK(scene.Moving(1) == nullptr);
    CHECK(scene.Moving(2) == &base);

    chosen[0] = &base;
    meshes.BeginPacket(1);
    CHECK(meshes.Dense(resolve));
    CHECK(scene.Moving(0) == &base);
}

TEST(scene_attribute_growth_copies_only_the_old_prefix_and_preserves_offsets)
{
    using Plan = DxrScene::AttributePlan;
    constexpr uint32_t mib = 1u << 20;
    constexpr Plan initial(0,0,500,0);
    CHECK(initial.capacity == 96*mib && !initial.copyBytes && !initial.repack);
    constexpr Plan grow(initial.capacity,23*mib,26*mib,mib);
    CHECK(grow.capacity == 144*mib && grow.copyBytes == 92*mib && !grow.repack);
    constexpr Plan large(initial.capacity,24*mib,40*mib+1,0);
    CHECK(large.capacity == 160*mib+65536 && large.copyBytes == initial.capacity);
    constexpr Plan fits(initial.capacity,22*mib,24*mib,mib);
    CHECK(fits.capacity == initial.capacity && !fits.copyBytes && !fits.repack);
    constexpr Plan compact(initial.capacity,23*mib,26*mib,2*mib);
    CHECK(compact.capacity == initial.capacity && !compact.copyBytes && compact.repack);
}

TEST(scene_scatter_preserves_partial_groups_and_rejects_unaddressable_ranges)
{
    using Job = DxrScene::ScatterJob;
    CHECK(Job::Groups(4,12,4) == 1);
    CHECK(Job::Groups(0,0,Job::Chunk) == 1);
    CHECK(Job::Groups(0,0,Job::Chunk+4) == 2);
    CHECK(Job::Groups(0,0,0) == 0);
    CHECK(Job::Groups(2,0,4) == 0);
    CHECK(Job::Groups(0,2,4) == 0);
    CHECK(Job::Groups(0,0,15) == 0);
    CHECK(Job::Groups(UINT32_MAX-3,0,8) == 0);
    CHECK(Job::Groups(0,UINT32_MAX-3,8) == 0);
    CHECK(Job::Groups(0,0,1ull<<32) == 0);
}

TEST(scene_fragmented_attributes_allow_one_bounded_gpu_migration)
{
    using Plan = DxrScene::AttributePlan;
    constexpr uint32_t mib = 1u << 20;
    constexpr Plan compact(96*mib,23*mib,26*mib,2*mib);
    CHECK(Plan::NearLimit(compact.capacity,23*mib));
    CHECK(!Plan::NearLimit(compact.capacity,22*mib));
    CHECK(!compact.PreferMigration(26*mib,0));
    CHECK(!compact.PreferMigration(26*mib,400*mib-1));
    CHECK(compact.PreferMigration(26*mib,400*mib));
    CHECK(!compact.PreferMigration(37*mib,900*mib));
    constexpr Plan migration(compact.capacity,23*mib,26*mib,0);
    CHECK(!migration.repack && migration.copyBytes == 92*mib);
    CHECK(migration.capacity == Plan::FirstGrowth);
    constexpr Plan later(migration.capacity,35*mib,38*mib,2*mib);
    CHECK(later.repack && !later.PreferMigration(38*mib,900*mib));
    CHECK(!Plan::NearLimit(later.capacity,35*mib));
}

TEST(scene_compact_world_hysteresis_avoids_streaming_layout_flips)
{
    using Plan = DxrScene::TopPlan;
    CHECK(!Plan::CompactWorld(9586,8975,true,false));
    CHECK(Plan::CompactWorld(9586,8975,true,true));
    CHECK(!Plan::CompactWorld(11419,10704,true,false));
    CHECK(Plan::CompactWorld(11419,10704,true,true));
    CHECK(Plan::CompactWorld(12000,11000,true,false));
    CHECK(!Plan::CompactWorld(12000,11001,true,false));
    CHECK(Plan::CompactWorld(12000,11250,true,true));
    CHECK(!Plan::CompactWorld(12000,11251,true,true));
    CHECK(Plan::CompactWorld(12000,11872,false,false));
    CHECK(!Plan::CompactWorld(12000,11873,false,true));
    CHECK(!Plan::CompactWorld(12000,0,true,true));
}

TEST(scene_compact_world_reserve_never_crosses_layout_or_buffer_boundaries)
{
    using Plan = DxrScene::TopPlan;
    const auto size = Plan::Capacity(10704,true);
    CHECK(Plan::SameLayout(size,Plan::Capacity(10706,true,size),10704,10706));
    CHECK(!Plan::SameLayout(size,size,10704,0));
    CHECK(!Plan::SameLayout(size,size,0,10704));
    CHECK(!Plan::SameLayout(0,0,0,0));
    CHECK(!Plan::SameLayout(10704,10705,10704,10705));
    for (uint32_t count=1; count<=RenderScene::MaxInstances; ++count)
    {
        const auto capacity = Plan::Capacity(count,true,Plan::Capacity(count,true)+128);
        CHECK(capacity >= count && capacity <= RenderScene::MaxInstances);
        CHECK(capacity-count <= 255 && capacity-count < count);
    }
}

TEST(scene_slot_keys_distinguish_mirrored_placements_and_ignore_orientation)
{
    RenderScene::Instance item{};
    item.Transform[0][3] = 12.f;
    item.Transform[1][3] = 7.f;
    const auto original = DxrScene::SlotLocation(item);
    item.Transform[0][0] = -1.f;
    CHECK(DxrScene::SlotLocation(item) == original);
    item.Transform[0][3] = -12.f;
    item.Transform[1][3] = -7.f;
    CHECK(DxrScene::SlotLocation(item) != original);
}

TEST(scene_sparse_slots_preserve_every_live_descriptor_below_the_new_count)
{
    // Exhaust all pin/missing masks, including consecutive holes at both
    // ends. Each input must be examined exactly once, even when all skip.
    for (unsigned count=0; count<=10; ++count)
        for (unsigned live=0; live<(1u<<count); ++live)
            for (bool stable : {false,true})
            {
                DxrScene::DescriptorSlots slots(count,stable);
                uint32_t placed=0, seen=0, slot=0;
                const auto size = unsigned(std::popcount(live));
                while (slots.Next(placed,slot))
                {
                    CHECK(slot < count);
                    if (slot >= count) break;
                    CHECK(!(seen & (1u<<slot)));
                    seen |= 1u<<slot;
                    if (!(live & (1u<<slot))) continue;
                    if (stable && slot < size) CHECK(slot == placed);
                    if (!stable) CHECK(placed == unsigned(std::popcount(live & ((1u<<slot)-1u))));
                    ++placed;
                }
                CHECK(placed == size);
                CHECK(seen == (1u<<count)-1u);
            }
}

TEST(scene_sparse_slots_limit_descriptor_churn_during_streaming)
{
    using Plan = DxrScene::TopPlan;
    constexpr uint32_t size = 19000;
    for (bool stable : {false,true})
    {
        DxrScene::DescriptorSlots slots(size,stable);
        uint32_t slot, placed=0, moved=0;
        while (slots.Next(placed,slot))
        {
            if (slot == 23 || slot == 841 || slot == 13000 || slot == size-1) continue;
            moved += slot != placed;
            ++placed;
        }
        CHECK(placed == size-4);
        CHECK(moved == (stable ? 3u : placed-23));
        CHECK(Plan::HighChurn(placed,moved,moved) == !stable);
    }
    CHECK(!Plan::HighChurn(16000,1000,8000));
    CHECK(Plan::HighChurn(16000,1001,1001));
    CHECK(Plan::HighChurn(16000,0,8001));
}

TEST(scene_sparse_slots_keep_dense_actors_in_front_of_a_pinned_static_tail)
{
    const std::array<unsigned,8> order{1,0,3,2,7,5,4,6};
    DxrScene::DescriptorSlots slots(unsigned(order.size()),true);
    uint32_t slot, placed=0;
    std::vector<unsigned> input;
    while (slots.Next(placed,slot))
    {
        if (order[slot] == 3 || order[slot] == 6) continue;
        input.push_back(order[slot]);
        ++placed;
    }
    const std::vector<unsigned> expected{1,0,4,2,7,5};
    CHECK(input == expected);
}

TEST(scene_world_input_probe_rebases_only_surviving_rows)
{
    using DxrScene::RebaseInput;
    CHECK(RebaseInput(2,2,8,5,9) == 5);
    CHECK(RebaseInput(5,2,8,5,9) == 8);
    CHECK(RebaseInput(6,2,8,5,9) == UINT32_MAX);
    CHECK(RebaseInput(1,2,8,5,9) == UINT32_MAX);
    CHECK(RebaseInput(8,2,8,0,12) == UINT32_MAX);
    CHECK(RebaseInput(6,5,8,0,10) == 1);
    CHECK(RebaseInput(UINT32_MAX,0,0,1,7) == UINT32_MAX);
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

TEST(scene_pose_bounds_follow_only_weighted_matrices_and_keep_bind_positions)
{
    DxrScene::PoseState mesh;
    mesh.bindPaletteBytes = 192*48;
    mesh.pose.resize(mesh.bindPaletteBytes);
    mesh.weightedBones[2] = uint64_t{1} << 63;
    const float bounds[2][3]{{-1,-2,-3},{2,3,4}};
    float box[2][3]{};
    const float matrix[12]{-2,0,0, 0,1,0, 0,0,1, 8,-1,2};
    std::memcpy(mesh.pose.data()+191*48,matrix,sizeof(matrix));
    const float invalid = std::numeric_limits<float>::quiet_NaN();
    std::memcpy(mesh.pose.data()+36,&invalid,sizeof(invalid));
    CHECK(mesh.LocalPoseBounds(bounds,box));
    CHECK(box[0][0] == -1 && box[1][0] == 10);
    CHECK(box[0][1] == -3 && box[1][1] == 3);
    CHECK(box[0][2] == -3 && box[1][2] == 6);
    mesh.weightedBones[0] = 1u;
    CHECK(!mesh.LocalPoseBounds(bounds,box));
    mesh.weightedBones = {};
    CHECK(mesh.LocalPoseBounds(bounds,box));
    CHECK(!std::memcmp(box,bounds,sizeof(box)));
    // A changed palette length invalidates the bind-time mask.
    mesh.bindPaletteBytes = 48;
    CHECK(!mesh.LocalPoseBounds(bounds,box));
}

TEST(scene_pose_bounds_include_the_last_deformation_node)
{
    DxrScene::PoseState mesh;
    mesh.deform = true;
    mesh.pose.resize(8*48);
    const float delta[3]{-4,2,1};
    std::memcpy(mesh.pose.data()+48+26*12,delta,sizeof(delta));
    const float bounds[2][3]{{-1,-2,-3},{2,3,4}};
    float box[2][3]{};
    CHECK(mesh.LocalPoseBounds(bounds,box));
    CHECK(box[0][0] == -5 && box[1][0] == 2);
    CHECK(box[0][1] == -2 && box[1][1] == 5);
    CHECK(box[0][2] == -3 && box[1][2] == 5);
    mesh.pose.resize(7*48);
    CHECK(!mesh.LocalPoseBounds(bounds,box));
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
        CHECK(plan.jobs[0].scratchOffset == 0 && plan.jobs[1].scratchOffset == 512 && plan.jobs[2].scratchOffset == 1024);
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

TEST(scene_top_plan_retains_one_spare_block_only_on_small_contractions)
{
    using Plan = DxrScene::TopPlan;
    constexpr uint32_t previous = Plan::Capacity(16385,true);
    CHECK(previous == 16512);
    CHECK(Plan::Capacity(16384,true,previous) == previous);
    CHECK(Plan::Capacity(16257,true,previous) == previous);
    CHECK(Plan::Capacity(16256,true,previous) == 16256);
    CHECK(Plan::Capacity(16513,true,previous) == 16640);
    CHECK(Plan::Capacity(16383,false,previous) == 16383);
    CHECK(Plan::Capacity(512,true,640) == 512);
    CHECK(Plan::Capacity(0,true,previous) == 0);
    CHECK(Plan::Capacity(16384,true,16400) == 16384);
    CHECK(Plan::Capacity(32768,true,32896) == 32768);
}

TEST(scene_storefront_reflection_survives_thin_glass_classification)
{
    using Plan = DxrScene::TopPlan;
    namespace I = RenderScene::InstanceFlags;
    // A reflective building window uses both material roles. Visibility
    // needs bit 1 while transmission and the compact world need bit 3.
    constexpr auto facade = I::StaticArchitecture | I::ThinTransmissive | I::ThinGlass;
    const auto mask = Plan::SurfaceMask(facade);
    CHECK(mask == 0x0au);
    CHECK((mask & DxrScene::StorefrontMask) != 0u);
    CHECK((mask & DxrScene::ThinPaneMask) != 0u);
    CHECK(Plan::Lists(mask) == (Plan::Panes | Plan::World));
    CHECK(Plan::SurfaceMask(I::DynamicRigid | I::ThinGlass) == 0x08u);
    CHECK(Plan::SurfaceMask(I::ThinTransmissive) == 0x02u);
    CHECK(Plan::SurfaceMask(I::Layer | facade) == 0x10u);
    CHECK(Plan::SurfaceMask(I::StaticArchitecture) == 1u);
    CHECK(Plan::SurfaceMask(I::Emissive) == 5u);
    CHECK(Plan::SurfaceMask(I::EmissiveOnly | I::Emissive) == 4u);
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
    frame.Fx.Paint.DisabledQuality |= RenderScene::AccelerationOptions::StableTop;
    decoded = RenderScene::AccelerationOptions::Read(frame);
    CHECK(!decoded.stableTop && decoded.stableSlots);
    CHECK(!decoded.compactWorld && !decoded.weightedPoses);
    CHECK(DxrScene::TopPlan::Capacity(17663,decoded.stableTop) == 17663);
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
