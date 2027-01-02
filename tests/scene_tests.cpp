#include "check.hpp"
#include "debug_transfer.hpp"
#include "raytracing_scene_protocol.hpp"
#include "vehicle_plates.hpp"
#include "vehicle_motion.hpp"
#include "shader_identity.hpp"
#include "material_filter.hpp"
#include "script_display.hpp"
#include "building_swaps.hpp"
#include "static_pool_scan.hpp"
#include "interior_visibility.hpp"
#include "renderer/half.hpp"
#include "renderer/skyline.hpp"
#include "renderer/emission.hpp"
#include "renderer/materials.hpp"
#include "renderer/ray_budget.hpp"
#include "renderer/resolution_budget.hpp"
#include "renderer/resize_targets.hpp"
#include "renderer/temporal_filter.hpp"
#include "renderer/occlusion_query.hpp"
#include "renderer/view.hpp"
#include "renderer/light_depth.hpp"
#include "renderer/shadow_cascade.hpp"
#include "renderer/frame_comparison.hpp"
#include "renderer/frame_pacing.hpp"
#include "renderer/caster_motion.hpp"
#include "renderer/gpu_profile.hpp"
#include "renderer/display_transfer.hpp"
#include "renderer/draw_binding.hpp"
#include "renderer/residency.hpp"
#include "renderer/texture_decode.hpp"
#include "renderer/writer.hpp"
#include "renderer/reflector.hpp"
#include "renderer/screen_targets.hpp"
#include "renderer/effect_cache.hpp"
#include "renderer/irradiance_grid.hpp"
#include "renderer/water_wake.hpp"
#include "helper/effectstudy.hpp"
#include "helper/nrdcamera.hpp"
#include "helper/renderer_screen.hpp"
#include "helper/renderer_temporal_inputs.hpp"
#include "helper/lightingstudy.hpp"
#include "helper/dxrflags.hlsli"
#include "helper/dxrinstance.hlsli"
#include "helper/dxrspray.hpp"
#include "helper/upscaleinputflags.hlsli"
#include "helper/rasterhistory.hlsli"
#include "helper/reflectionstamp.hlsli"
#include "helper/dxrglassbounds.hpp"
#include "helper/dxrbuildplan.hpp"
#include "helper/dxropacity.hpp"
#include "helper/transmissionstudy.hpp"
#include "helper/dxrspritegroups.hpp"
#include "helper/effectorder.hpp"
#include "helper/dxrmis.hlsli"
#include "helper/dxrlightinggrid.hlsli"
#include "helper/dxrlightbudget.hpp"
#include "helper/dxrlighthistory.hpp"
#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <memory>
#include <string>
#include <vector>
#ifdef _WIN32
#include <filesystem>
#include <process.h>
#include "upscaler_protocol.hpp"
#endif

namespace RS = RenderScene;

TEST(debug_transfer_pads_only_the_final_block_and_stops_on_io_failure)
{
    using namespace DebugTransfer;
    std::vector<uint8_t> data(BlockBytes + 3, 0);
    data[BlockBytes] = 0xff;
    data[BlockBytes+1] = 0xee;
    data[BlockBytes+2] = 0xdd;
    std::string encoded;
    size_t reads = 0;
    auto read = [&](size_t offset, size_t count) -> const uint8_t*
    {
        ++reads;
        return count && count <= BlockBytes && offset + count <= data.size() ? data.data() + offset : nullptr;
    };
    auto write = [&](std::string_view block) { encoded.append(block); return true; };
    CHECK(WriteBase64(0,read,write));
    CHECK(encoded.empty() && reads == 0);
    const std::string prefix(BlockBytes / 3 * 4,'A');
    const char* tails[] = {"","/w==","/+4=","/+7d"};
    for (size_t n = 0; n <= 3; ++n)
    {
        encoded.clear();
        CHECK(WriteBase64(BlockBytes+n,read,write));
        CHECK(encoded == prefix + tails[n]);
    }
    reads = 0;
    CHECK(!WriteBase64(data.size(),read,[](std::string_view) { return false; }));
    CHECK(reads == 1);
    encoded.clear();
    auto shortRead = [&](size_t offset, size_t count) { return offset ? nullptr : read(offset,count); };
    CHECK(!WriteBase64(data.size(),shortRead,write));
    CHECK(encoded == prefix);
}

TEST(cascade_reuse_includes_the_receivers_scale_offset_and_depth_origin)
{
    float frame[0x270 / 4]{};
    frame[0] = 2;
    frame[1] = -1;
    frame[4] = 1;
    frame[8] = 0.25f;
    frame[10] = 0.25f;
    frame[0x60 / 4] = frame[0x60 / 4 + 5] = 1;
    frame[0x250 / 4 + 2] = 1;
    float* camera = frame + 0x260 / 4;
    camera[2] = 10;
    const auto drawn = RS::ShadowProjection::Read(frame, 2);
    CHECK(drawn.rows[0][0] == 1 && drawn.rows[0][3] == 0.5);
    CHECK(drawn.rows[2][2] == -1 && drawn.rows[2][3] == 10);
    float texels, depth;
    auto fits = [&] { return drawn.Fits(RS::ShadowProjection::Read(frame, 2), camera, 85, 2048, texels, depth); };
    frame[11] = 2; // The fourth quarter cannot affect the third.
    CHECK(fits());
    frame[10] += 0.5f / 8192;
    CHECK(fits() && texels == 0.5f);
    frame[10] += 0.25f / 8192;
    CHECK(!fits());
    frame[10] = 0.25f;
    frame[14] = 0.5f / 2048;
    CHECK(fits() && texels == 0.5f);
    camera[2] += 0.0625f;
    CHECK(!fits() && depth == 0.0625f);
}

TEST(cascade_reuse_checks_the_far_edge_even_when_the_centre_matches)
{
    RS::ShadowProjection drawn{};
    drawn.rows[0][0] = drawn.rows[1][1] = drawn.rows[2][2] = 1;
    float camera[] = { 1024, 0, 0 };
    float texels, depth;
    auto current = drawn;
    current.rows[0][0] += 1.0 / (8192 * 256);
    current.rows[0][3] -= 1024.0 / (8192 * 256);
    CHECK(drawn.Fits(current, camera, 128, 2048, texels, depth) && texels == 0.5f);
    CHECK(!drawn.Fits(current, camera, 256, 2048, texels, depth) && texels == 1);
    current = drawn;
    current.rows[2][2] = 0;
    CHECK(!drawn.Fits(current, camera, 256, 2048, texels, depth));
    current = drawn;
    current.rows[0][3] = std::numeric_limits<double>::quiet_NaN();
    CHECK(!drawn.Fits(current, camera, 256, 2048, texels, depth));
}

TEST(object_motion_reuses_only_the_same_palette_pair_within_one_capture)
{
    GtaIV::MotionPoseComparison poses;
    int calls = 0;
    bool moved = true, partial = false;
    auto compare = [&] { ++calls; return moved; };
    CHECK(poses.NeedsReplay(0, 0, true, partial, compare));
    CHECK(poses.NeedsReplay(0, 0, true, partial, compare) && calls == 1);
    moved = false;
    CHECK(!poses.NeedsReplay(0, 576, true, partial, compare));
    CHECK(!poses.NeedsReplay(0, 576, true, partial, compare) && calls == 2);
    moved = true;
    CHECK(poses.NeedsReplay(576, 576, true, partial, compare) && calls == 3);
    poses = {};
    moved = false;
    CHECK(!poses.NeedsReplay(576, 576, true, partial, compare) && calls == 4);
    CHECK(!partial);
}

TEST(object_motion_marks_unreplayed_animation_partial_only_when_the_palette_changes)
{
    GtaIV::MotionPoseComparison poses;
    bool partial = false;
    int calls = 0;
    auto compare = [&] { return ++calls > 1; };
    CHECK(!poses.NeedsReplay(0, 0, false, partial, compare));
    CHECK(!partial && calls == 1);
    CHECK(!poses.NeedsReplay(576, 0, false, partial, compare));
    CHECK(partial && calls == 2);
    CHECK(!poses.NeedsReplay(1152, 0, false, partial, compare));
    CHECK(partial && calls == 2);
    // A previous failure must not suppress a supported replay.
    CHECK(poses.NeedsReplay(1152, 0, true, partial, compare));
    CHECK(partial && calls == 3);
}

TEST(draw_bindings_skip_only_identical_successful_uploads_within_one_replay)
{
    struct Stream
    {
        unsigned buffer, offset, stride;
        bool operator==(const Stream&) const = default;
    };
    RS::DrawBinding<Stream> slot;
    unsigned calls = 0;
    auto apply = [&](const Stream& key) {
        ++calls;
        return key.buffer != 3;
    };
    CHECK(slot.Set({0,0,0},apply) && calls == 1);
    CHECK(slot.Set({0,0,0},apply) && calls == 1);
    CHECK(slot.Set({1,0,0},apply) && calls == 2);
    CHECK(slot.Set({1,0,32},apply) && calls == 3);
    CHECK(slot.Set({1,4,32},apply) && calls == 4);
    CHECK(!slot.Set({3,4,32},apply) && calls == 5);
    CHECK(!slot.Set({3,4,32},apply) && calls == 6);
    CHECK(slot.Set({1,4,32},apply) && calls == 7);
    RS::DrawBinding<Stream> nextTile;
    CHECK(nextTile.Set({1,4,32},apply) && calls == 8);
}

TEST(object_motion_count_filter_preserves_wheel_and_collision_candidates)
{
    GtaIV::MotionDrawCounts counts;
    CHECK(!counts.Possible(919));
    for (unsigned n : {3593u,2950u,1949u,837u,780u,771u,176u,24u,919u}) counts.Add(n);
    CHECK(counts.Possible(3593) && !counts.MayRepeat(3593));
    CHECK(counts.Possible(919) && !counts.MayRepeat(919));
    counts.Add(919);
    CHECK(counts.MayRepeat(919));
    counts.Add(3593 + 32);
    CHECK(counts.MayRepeat(3593) && counts.MayRepeat(3593 + 32));
    counts = {};
    for (unsigned n = 0; n < 32; ++n)
    {
        CHECK(!counts.Possible(n));
        counts.Add(n);
        CHECK(counts.Possible(n) && !counts.MayRepeat(n));
        counts.Add(n);
        CHECK(counts.MayRepeat(n));
    }
}

TEST(object_motion_matches_the_addressed_positions_and_topology)
{
    using Stream = GtaIV::MotionStream;
    const auto mesh = Stream::From(64, 32, 0, 4, 4, 2);
    CHECK(mesh == Stream::From(0, 32, 2, 4, 4, 2));
    CHECK(mesh == Stream::From(100, 32, -1, 0, 4, 2));
    CHECK(mesh != Stream::From(64, 32, 1, 4, 4, 2));
    CHECK(mesh != Stream::From(64, 24, 0, 4, 4, 2));
    CHECK(mesh != Stream::From(64, 32, 0, 8, 4, 2));
    CHECK(mesh != Stream::From(64, 32, 0, 4, 5, 2));
    CHECK(mesh != Stream::From(64, 32, 0, 4, 4, 3));
    CHECK(mesh != Stream::From(64, 32, 0, 4, 4, 2, true));
    CHECK(Stream::From(64, 32, 0, 4, 4, 2, true) == Stream::From(0, 32, 2, 4, 4, 2, true));
    CHECK(Stream::From(0, 32, -1, 0, 4, 2).origin == -32);
    CHECK(Stream::From(0, 32, 1 << 27, 0, 4, 2).origin == (int64_t(1) << 32));
}

TEST(shader_identity_rechecks_recycled_addresses_and_retries_failed_reads)
{
    GtaIV::ShaderIdentityCache cache;
    uint32_t words[]{0x69737546,0x68536E6F,0x72656461,2762,0x3f59999a,0x3f200000,0xbe800000,0x46800000};
    unsigned reads = 0;
    bool ready = false;
    uint32_t bytes = sizeof(words);
    auto read = [&](void* data, uint32_t* size) {
        ++reads;
        if (!data) *size = bytes;
        else if (!ready || *size != sizeof(words)) return false;
        else std::memcpy(data,words,sizeof(words));
        return true;
    };
    CHECK(!cache.Lookup(nullptr,false,0,read).number && reads == 0);
    CHECK(!cache.Lookup(words,false,0,read).number && reads == 2);
    ready = true;
    auto id = cache.Lookup(words,false,0,read);
    CHECK(id.number == 2762 && !id.vehicleGlass && reads == 4);
    CHECK(cache.Lookup(words,false,0,read).number == 2762 && reads == 4);
    words[3] = 2763;
    CHECK(cache.Lookup(words,false,1,read).number == 2763 && reads == 6);
    words[3] = 670;
    id = cache.Lookup(words,true,1,read);
    CHECK(id.number == 670 && id.vehicleGlass && reads == 8);
    for (int i = 0; i < 4; ++i) std::swap(words[i],words[i+4]);
    id = cache.Lookup(words,true,2,read);
    CHECK(id.number == 670 && id.vehicleGlass && reads == 10);
    words[0] = words[4] = 0;
    --bytes;
    CHECK(!cache.Lookup(words,true,3,read).number && reads == 11);
    ++bytes;
    id = cache.Lookup(words,true,3,read);
    CHECK(id.number == (0x80000000u | bytes) && !id.vehicleGlass && reads == 13);
}

TEST(vehicle_motion_follows_the_wheel_shader_even_with_unused_blend_channels)
{
    using Path = GtaIV::MotionPath;
    for (unsigned id : {2760u,2762u})
        CHECK(GtaIV::VehicleMotionPath(id,true,true) == Path::Tire);
    for (unsigned id : {2728u,2730u,2737u,2739u})
        CHECK(GtaIV::VehicleMotionPath(id,true,true) == Path::Rigid);
    for (unsigned id : {2729u,2731u,2738u,2740u,2761u,2763u})
    {
        CHECK(GtaIV::VehicleMotionPath(id,true,true) == Path::SingleBone);
        CHECK(GtaIV::VehicleMotionPath(id,true,false) == Path::SingleBone);
        CHECK(GtaIV::VehicleMotionPath(id,false,true) == Path::MissingIndices);
    }
    CHECK(GtaIV::VehicleMotionPath(0,false,false) == Path::Rigid);
    CHECK(GtaIV::VehicleMotionPath(0,true,false) == Path::SingleBone);
    CHECK(GtaIV::VehicleMotionPath(0x80000010u,true,true) == Path::Weighted);
}

TEST(rigid_tire_motion_tracks_spin_suspension_and_deformation_independently_of_jitter)
{
    CHECK(GtaIV::RigidTireShader(2760) && GtaIV::RigidTireShader(2762));
    CHECK(!GtaIV::RigidTireShader(2761) && !GtaIV::RigidTireShader(2763));
    CHECK(!GtaIV::RigidTireShader(2764) && !GtaIV::RigidTireShader(0));
    CHECK(GtaIV::SkinnedTireShader(2761) && GtaIV::SkinnedTireShader(2763));
    CHECK(!GtaIV::SkinnedTireShader(2760) && !GtaIV::SkinnedTireShader(2764));
    CHECK(GtaIV::WheelPose::CanTrack(0.f));
    CHECK(GtaIV::WheelPose::CanTrack(0.15f * 0.15f));
    CHECK(!GtaIV::WheelPose::CanTrack(1.5f * 1.5f));
    CHECK(!GtaIV::WheelPose::CanTrack(std::numeric_limits<float>::quiet_NaN()));
    GtaIV::WheelPose base;
    base.data[0] = base.data[5] = base.data[10] = base.data[15] = 1.f;
    base.data[12] = -0.75f;
    base.data[13] = 1.4f;
    auto next = base;
    next.data[24] = 0.8f;
    next.data[40] = 0.001f;
    CHECK(next.Valid() && !next.Changed(base));
    next.data[5] = next.data[10] = 0.f;
    next.data[6] = 1.f;
    next.data[9] = -1.f;
    CHECK(next.Changed(base));
    CHECK(next.Center()[0] == -0.75f && next.Center()[1] == 1.4f);
    next = base;
    next.data[14] += 0.03f;
    CHECK(next.Changed(base));
    next = base;
    next.data[21] = -0.2f;
    CHECK(!next.Changed(base));
    next.data[42] = 1.f;
    CHECK(next.Changed(base));
    base.data[42] = 1.f;
    CHECK(next.Changed(base));
    next.data[38] = std::numeric_limits<float>::quiet_NaN();
    CHECK(!next.Valid());
}

TEST(wheel_lod_history_requires_a_nearby_hub_with_matching_scale_axle_and_handedness)
{
    GtaIV::WheelPose old;
    old.data[0] = old.data[5] = old.data[10] = 1.f;
    old.data[12] = -0.75f;
    old.data[13] = 1.5f;
    auto next = old;
    next.data[14] += 0.09f;
    next.data[5] = next.data[10] = -1.f;
    next.data[38] = 16.f;
    next.data[40] = 0.002f;
    CHECK(next.CompatibleHub(old));
    next.data[13] = -1.5f;
    CHECK(!next.CompatibleHub(old));
    next = old;
    next.data[12] = 0.75f;
    CHECK(!next.CompatibleHub(old));
    next = old;
    next.data[0] = next.data[5] = -1.f;
    CHECK(!next.CompatibleHub(old));
    next = old;
    next.data[5] = -1.f;
    CHECK(!next.CompatibleHub(old));
    next.data[5] = 1.1f;
    CHECK(!next.CompatibleHub(old));
    next = old;
    next.data[42] = 1.f;
    CHECK(!next.CompatibleHub(old));
}

TEST(interpolated_tire_preserves_the_hub_steering_and_contact_patch_during_fast_spin)
{
    for (float side : {-1.f,1.f})
    {
        GtaIV::WheelPose old;
        old.data[0] = side;
        old.data[5] = 2.f;
        old.data[10] = 3.f;
        old.data[12] = side*0.75f;
        old.data[13] = -1.5f;
        old.data[14] = -0.3f;
        old.data[21] = -0.6f;
        old.data[38] = 10.f;
        old.FinishCapture(0.001f,0.f,true);
        auto current = old;
        // Steer the axle, then roll a quarter turn around local X.
        current.data[0] = side*0.8f;
        current.data[1] = side*0.6f;
        current.data[5] = 0.f;
        current.data[6] = 2.f;
        current.data[8] = 1.8f;
        current.data[9] = -2.4f;
        current.data[10] = 0.f;
        current.data[14] += 0.1f;
        current.data[21] = -0.5f;
        current.data[38] = 11.f;
        current.FinishCapture(0.f,0.001f,true);
        auto replay = old;
        CHECK(replay.StabilizeSpin(current));
        CHECK(replay.data[0] == side && replay.data[1] == 0.f);
        CHECK(std::abs(replay.data[6]-2.f) < 1e-5f && std::abs(replay.data[9]+3.f) < 1e-5f);
        CHECK(replay.data[5] == 0.f && replay.data[10] == 0.f);
        for (unsigned i = 12; i < GtaIV::WheelPose::Registers*4; ++i)
            CHECK(replay.data[i] == old.data[i]);
    }
}

TEST(interpolated_tire_keeps_the_contact_displacement_in_the_previous_road_frame)
{
    GtaIV::WheelPose old;
    old.data[0] = 1.f;
    old.data[5] = 2.f;
    old.data[10] = 3.f;
    old.data[17] = -0.15f;
    old.data[18] = 0.8f;
    old.FinishCapture(0.f,0.f,true);
    for (int degrees : {-180,-90,-25,25,90,180})
    {
        const float angle = degrees * 0.01745329252f;
        auto current = old;
        current.data[5] = 2.f*std::cos(angle);
        current.data[6] = 2.f*std::sin(angle);
        current.data[9] = -3.f*std::sin(angle);
        current.data[10] = 3.f*std::cos(angle);
        auto replay = old;
        CHECK(replay.StabilizeSpin(current));
        for (int k = 0; k < 3; ++k)
        {
            const auto displacement = [k](const GtaIV::WheelPose& pose) {
                return pose.data[17]*pose.data[4+k] + pose.data[18]*pose.data[8+k];
            };
            CHECK(std::abs(displacement(replay)-displacement(old)) < 1e-5f);
        }
    }
}

TEST(interpolated_tire_limits_radial_shrinkage_and_rejects_unrelated_bases)
{
    GtaIV::WheelPose old;
    old.data[0] = old.data[5] = old.data[10] = 1.f;
    for (int degrees = -180; degrees <= 180; ++degrees)
    {
        const float angle = degrees * 0.01745329252f;
        auto current = old;
        current.data[5] = current.data[10] = std::cos(angle);
        current.data[6] = std::sin(angle);
        current.data[9] = -current.data[6];
        auto replay = old;
        const bool changed = replay.StabilizeSpin(current);
        if (std::abs(degrees) <= 2) CHECK(!changed && replay.SameUpload(old));
        if (std::abs(degrees) >= 9) CHECK(changed);
        const float y = (current.data[5]+replay.data[5])*0.5f;
        const float z = (current.data[6]+replay.data[6])*0.5f;
        CHECK(y*y+z*z > 0.95f);
        CHECK(std::abs(RS::BasisDeterminant(replay.data,replay.data+4,replay.data+8)-1.f) < 1e-5f);
    }
    for (float bad : {0.f,-1.f,std::numeric_limits<float>::quiet_NaN()})
    {
        auto current = old;
        current.data[0] = bad;
        current.data[5] = current.data[10] = -1.f;
        auto replay = old;
        CHECK(!replay.StabilizeSpin(current) && replay.SameUpload(old));
    }
}

TEST(tyre_motion_preserves_exclusive_and_shared_poses_in_a_full_atlas)
{
    GtaIV::MotionPaletteRows tyre, body, overflow;
    int32_t rows = 0;
    CHECK(!tyre.Reserve(0,rows,2));
    CHECK(!tyre.Reserve(0,rows,2));
    CHECK(body.Reserve(-1,rows,2));
    CHECK(!body.Reserve(0,rows,2));
    CHECK(!overflow.Reserve(0,rows,2));
    CHECK(tyre.Base() == 0 && body.Base() == 1 && overflow.Base() == -1);
    int uploads = 0;
    auto write = [&](int32_t row, bool exclusive) {
        ++uploads;
        CHECK(row == 0 && exclusive);
        return true;
    };
    CHECK(tyre.TireRow(0,rows,2,write) == 0);
    CHECK(body.TireRow(0,rows,2,write) == -1);
    CHECK(overflow.TireRow(0,rows,2,write) == -1);
    CHECK(tyre.TireRow(0,rows,2,write) == 0);
    CHECK(rows == 2 && uploads == 1);
}

TEST(tyre_motion_reuses_interleaved_endpoint_pairs_and_leaves_base_rows_intact)
{
    GtaIV::MotionPaletteRows a, b;
    int32_t rows = 0;
    CHECK(!a.Reserve(0,rows,4));
    CHECK(!b.Reserve(0,rows,4));
    CHECK(a.Reserve(-1,rows,4));
    CHECK(b.Reserve(1,rows,4));
    CHECK(!a.Reserve(0,rows,4) && !b.Reserve(1,rows,4));
    int uploads = 0;
    auto write = [&](int32_t row, bool exclusive) {
        ++uploads;
        CHECK(!exclusive && row >= 2 && row < 4);
        return uploads != 2;
    };
    CHECK(a.TireRow(0,rows,4,write) == 2);
    CHECK(b.TireRow(0,rows,4,write) == -1);
    CHECK(a.TireRow(0,rows,4,write) == 2);
    CHECK(b.TireRow(1,rows,4,write) == 3);
    CHECK(b.TireRow(1,rows,4,write) == 3);
    CHECK(a.Base() == 0 && b.Base() == 1 && rows == 4 && uploads == 3);
}

TEST(interpolated_skinned_tires_correct_only_rolling_bones_in_the_previous_copy)
{
    // VS4 columns for a mirrored wheel with two different radial scales.
    const float previous[36] = {
        1,0,0,0, 0,1,0,0, 0,0,1,0,
        -1,0,0,-0.75f, 0,2,0,1.5f, 0,0,3,-0.3f,
        1,0,0,0.75f, 0,1,0,1.5f, 0,0,1,-0.3f
    };
    const float current[36] = {
        1,0,0,0, 0,1,0,0, 0,0,1,0,
        -1,0,0,-0.75f, 0,0,-3,1.5f, 0,2,0,-0.2f,
        // A similar rotation about a different origin must be left alone.
        1,0,0,0.75f, 0,0,-1,-1.5f, 0,1,0,-0.3f
    };
    float replay[36];
    std::memcpy(replay,previous,sizeof(replay));
    CHECK(!GtaIV::StabilizeTirePalette(replay,previous));
    CHECK(GtaIV::StabilizeTirePalette(replay,current));
    for (int i = 0; i < 36; ++i)
    {
        const float expected = i == 17 || i == 18 || i == 21 || i == 22 ? current[i] : previous[i];
        CHECK(std::abs(replay[i]-expected) < 1e-5f);
    }
    CHECK(previous[17] == 2.f && previous[22] == 3.f);
    CHECK(replay[23] == previous[23] && current[23] != previous[23]);
    CHECK(!GtaIV::StabilizeTirePalette(replay,current));
}

TEST(wheel_history_rejects_collapsed_axes_at_a_stationary_hub_but_keeps_mirrored_wheels)
{
    GtaIV::WheelPose pose;
    pose.data[12] = 0.75f;
    pose.data[13] = -1.5f;
    CHECK(!pose.Valid() && pose.CollapsedToPoint());
    pose.data[0] = -1.f;
    pose.data[5] = pose.data[10] = 1.f;
    CHECK(pose.Valid() && !pose.CollapsedToPoint());
    CHECK(RS::BasisDeterminant(pose.data,pose.data+4,pose.data+8) == -1.f);
    pose.data[10] = 0.f;
    pose.data[9] = 1.f;
    CHECK(!pose.Valid() && !pose.CollapsedToPoint());
    pose.data[10] = 1.e-10f;
    CHECK(!pose.Valid());
    pose.data[0] = pose.data[5] = pose.data[10] = 1.e20f;
    CHECK(!pose.Valid());
}

TEST(wheel_upload_ignores_transform_padding_and_keeps_each_raster_endpoint)
{
    GtaIV::WheelPose tire;
    tire.data[0] = tire.data[5] = tire.data[10] = 1.f;
    tire.data[12] = -0.75f;
    tire.FinishCapture(0.f, 0.f, false);
    auto rim = tire;
    for (int i : {3,7,11,15}) rim.data[i] = std::numeric_limits<float>::quiet_NaN();
    rim.FinishCapture(0.f, 0.f, false);
    CHECK(rim.Valid() && !rim.Changed(tire) && rim.SameUpload(tire));
    rim.FinishCapture(0.001f, 0.f, false);
    CHECK(!rim.Changed(tire) && !rim.SameUpload(tire));
    rim = tire;
    rim.data[39] = 2.f;
    CHECK(!rim.Changed(tire) && !rim.SameUpload(tire));
    rim.data[14] = std::numeric_limits<float>::quiet_NaN();
    rim.FinishCapture(0.f, 0.f, false);
    CHECK(!rim.Valid());
}

TEST(immediate_presentation_starts_its_clock_once_at_the_game_flip)
{
    using Outcome = RS::PresentOutcome;
    RS::PendingPresentation pending;
    CHECK(!pending.ObserveGamePresent());
    pending.Begin(false);
    CHECK(pending.ObserveGamePresent());
    CHECK(!pending.ObserveGamePresent()); // nested swap chain hook
    CHECK(pending && !pending.Generated());
    pending.Finish(Outcome::Shown);
    CHECK(!pending);

    pending.Begin(false); // a proxy bypassed both hooks
    pending.Finish(Outcome::RetryAtEnd);
    CHECK(!pending.ObserveGamePresent());
    pending.Finish(Outcome::Shown);
    CHECK(!pending);

    pending.Begin(true);
    CHECK(!pending.ObserveGamePresent() && pending.Generated());
    pending.Finish(Outcome::Shown);
    CHECK(!pending.ObserveGamePresent() && pending);
    pending.Finish(Outcome::Shown);
    CHECK(!pending);
}

TEST(deferred_presentation_has_one_slot_at_frame_end)
{
    using Outcome = RS::PresentOutcome;
    RS::PendingPresentation pending;
    CHECK(!pending && !pending.SkipGenerated());
    pending.Begin(true);
    CHECK(pending.Generated());
    pending.Finish(Outcome::Shown);
    CHECK(pending && !pending.Generated() && !pending.SkipGenerated());
    pending.Finish(Outcome::Shown);
    CHECK(!pending);

    // Reaching the final boundary before the first slot drops the
    // interpolation before taking its texture. A retry of the real
    // frame cannot bring back the discarded interpolation.
    pending.Begin(true);
    CHECK(pending.SkipGenerated());
    CHECK(pending && !pending.Generated() && !pending.SkipGenerated());
    pending.Finish(Outcome::RetryAtEnd);
    CHECK(pending && !pending.Generated());
    pending.Finish(Outcome::Shown);
    CHECK(!pending);

    pending.Begin(false);
    CHECK(pending && !pending.Generated() && !pending.SkipGenerated());
    pending.Finish(Outcome::Shown);
    CHECK(!pending);
    pending.Begin(true);
    pending.Finish(Outcome::RetryAtEnd);
    CHECK(pending && !pending.Generated() && !pending.SkipGenerated());
    pending.Finish(Outcome::Shown);
    CHECK(!pending);
    for (const auto failure : {Outcome::Expired,Outcome::Failed,Outcome::DeviceLost})
    {
        pending.Begin(true);
        pending.Finish(failure);
        CHECK(!pending);
        pending.Begin(false);
        pending.Finish(failure);
        CHECK(!pending);
    }
}

TEST(presentation_loss_suspends_device_work_until_reset_or_retry)
{
    RS::PresentationRetry retry;
    CHECK(!retry.Waiting(0) && !retry.deviceLost);
    retry.Defer(100,RS::PresentOutcome::DeviceLost);
    CHECK(retry.Waiting(2099) && retry.deviceLost);
    CHECK(!retry.Waiting(2100) && !retry.deviceLost);
    retry.Defer(2200);
    CHECK(retry.Waiting(2201) && !retry.deviceLost);
    retry.Defer(2300,RS::PresentOutcome::DeviceLost);
    CHECK(retry.Waiting(2301) && retry.deviceLost);
    retry = {};
    CHECK(!retry.Waiting(2301) && !retry.deviceLost);
}

TEST(presentation_draw_keeps_fractional_targets_and_clock_fallback)
{
    using RS::PresentationDraw;
    CHECK(PresentationDraw(0,0,0.2) == 0);
    CHECK(PresentationDraw(0,7000,0) == 0);
    CHECK(PresentationDraw(0,6011,0.2) == 1203);
    CHECK(PresentationDraw(0.25,6011,0.2) == 1);
    CHECK(PresentationDraw(4130,6011,0.7) == 4130);
    CHECK(PresentationDraw(4130.01,6011,0.7) == 4131);
    CHECK(PresentationDraw(UINT32_MAX,0,0) == UINT32_MAX);
    for (double predicted : {0.0, 0.5, 245.25, 6022.0, 6022.00001})
        for (double fraction : {0.0, 0.2, 0.7, 0.98})
        {
            const double target = predicted > 0.0 ? predicted : 5818.4 * fraction;
            const auto first = PresentationDraw(predicted,5818.4,fraction);
            CHECK((first == 0) == (target == 0.0));
            if (first) CHECK(first - 1 < target && first >= target);
        }
}

TEST(deferred_presentation_bounds_early_draws_and_missing_predictions)
{
    constexpr int64_t start = int64_t(1) << 55;
    RS::PresentationWindow window;
    window.Schedule(start, 40000);
    CHECK(!window.Due(start + 31999, true));
    CHECK(window.Due(start + 32000, true));
    CHECK(!window.Due(start + 39999, false));
    CHECK(window.Due(start + 40000, false));

    // The real frame starts its own interval at the actual generated Present.
    const auto generated = start + 53000;
    window.Schedule(generated, 100000);
    CHECK(!window.Due(start + 132999, true));
    CHECK(window.Due(start + 133000, true));
    CHECK(!window.Due(start + 152999, false));
    CHECK(window.Due(start + 153000, false));
    window.Schedule(generated, 0);
    CHECK(window.Due(generated, false));
}

TEST(deferred_pacing_checks_the_first_draw_after_a_slow_generation_submission)
{
    RS::PresentationWindow window;
    constexpr int64_t start = int64_t(1) << 55;
    window.Schedule(start, 40000);
    CHECK(window.CheckDraw(1, false, false));
    CHECK(!window.Due(start + 30000, false));
    CHECK(window.Due(start + 50000, false));
    CHECK(!window.CheckDraw(2, false, false));
    CHECK(window.CheckDraw(16, false, false));
    CHECK(window.CheckDraw(17, true, false));
    CHECK(window.CheckDraw(18, false, true));
    window.Schedule(start, 0);
    CHECK(window.CheckDraw(2, false, false));
}

TEST(deferred_pairs_expire_against_their_original_frame_even_on_late_retry)
{
    const int64_t start = int64_t(1) << 55;
    const int64_t frequency = 10000000;
    CHECK(!RS::FrameExpired(start, start, frequency));
    CHECK(RS::FrameIntervalMs(start, start, frequency) == 0.0);
    CHECK(!RS::FrameExpired(start, start + 2499999, frequency));
    CHECK(RS::FrameExpired(start, start + 2500000, frequency));
    CHECK(RS::FrameExpired(start, start - 1, frequency));
    CHECK(RS::FrameExpired(0, 0, frequency));
    CHECK(RS::FrameExpired(start, start, 0));
    CHECK(!RS::FrameExpired(start, start + 250, 1001));
    CHECK(RS::FrameExpired(start, start + 251, 1001));
    CHECK(RS::FrameIntervalMs(start, start + 2499999, frequency) > 0.0);
    CHECK(RS::FrameIntervalMs(start, start + 2500000, frequency) == 0.0);
    CHECK(RS::FrameIntervalMs(start, start - 1, frequency) == 0.0);
    CHECK(RS::FrameIntervalMs(0, 100, frequency) == 0.0);
    CHECK(RS::FrameIntervalMs(start, start + 1, 0) == 0.0);
    RS::PresentationCadence cadence{start, 16.0};
    cadence.Advance(start + 2400000, frequency);
    CHECK(RS::FrameIntervalMs(cadence.last, start + 2600000, frequency) == 20.0);
    CHECK(RS::FrameIntervalMs(start, start + 2600000, frequency) == 0.0);
}

TEST(scene_publication_distinguishes_temporal_cuts_from_retiring_the_world)
{
    namespace F = RS::ReflectionFlags;
    constexpr uint32_t input = F::Enabled | F::HistoryValid;
    const auto edit = RS::ScenePublication::Changes(false,input,F::Enabled | F::ResetCache);
    CHECK(edit.resetHistory && !edit.retirePrevious);
    const auto texture = RS::ScenePublication::Changes(false,input,input | F::ResetCache);
    CHECK(!texture.resetHistory && !texture.retirePrevious);
    const auto idle = RS::ScenePublication::Changes(false,0,0);
    CHECK(!idle.resetHistory && !idle.retirePrevious);
    const auto world = RS::ScenePublication::Changes(true,0,0);
    CHECK(world.resetHistory && world.retirePrevious);
}

TEST(rendered_present_intervals_survive_interpolation_resets_and_report_boundaries)
{
    RS::PresentationCadence cadence;
    RS::PresentationIntervals intervals;
    constexpr int64_t start = int64_t(1) << 55;
    constexpr int64_t frequency = 10000000;
    for (int i = 0; i < 300; ++i)
    {
        const auto now = start + i * 160000;
        cadence.Advance(now,frequency,true);
        intervals.Record(now,frequency,3u);
    }
    CHECK(cadence.milliseconds == 0.0);
    CHECK(intervals.samples == 299 && intervals.gaps == 0);
    CHECK(intervals.MeanMs() == 16.0 && intervals.peakMs == 16.0);
    intervals = intervals.NextReport();
    CHECK(intervals.samples == 0 && intervals.MeanMs() == 0.0 && intervals.peakMs == 0.0);
    const auto last = start + 299 * 160000;
    intervals.Record(last + 200000,frequency,3u);
    intervals.Record(last + 320000,frequency,3u);
    CHECK(intervals.samples == 2 && intervals.MeanMs() == 16.0 && intervals.peakMs == 20.0);
    intervals.Record(last + 2820000,frequency,3u); // 250 ms pause
    intervals.Record(last + 2980000,frequency,4u); // window hidden and shown again
    CHECK(intervals.gaps == 2 && intervals.samples == 2);
    intervals.Record(last + 3140000,frequency,4u);
    CHECK(intervals.samples == 3 && intervals.MeanMs() == 16.0);
    // Occluded presents have no visible timestamp. Do not span them
    // even if the same window becomes visible within 250 ms.
    intervals.Record(0,frequency,4u);
    intervals.Record(0,frequency,4u);
    intervals.Record(last + 3700000,frequency,4u);
    CHECK(intervals.samples == 3 && intervals.gaps == 3);
    intervals.Record(last + 3860000,frequency,4u);
    CHECK(intervals.samples == 4 && intervals.MeanMs() == 16.0);
}

TEST(rendered_intervals_ignore_visible_generated_flips_but_break_on_occlusion)
{
    RS::PresentationIntervals intervals;
    intervals.Record(100,1000,1u,true);
    intervals.Record(108,1000,1u,false);
    intervals.Record(116,1000,1u,true);
    CHECK(intervals.samples == 1 && intervals.MeanMs() == 16.0);
    intervals.Record(0,1000,1u,false);
    intervals.Record(132,1000,1u,true);
    CHECK(intervals.samples == 1 && intervals.gaps == 1);
    intervals.Record(148,1000,1u,true);
    CHECK(intervals.samples == 2 && intervals.MeanMs() == 16.0);
}

TEST(presentation_balance_exposes_alternating_gaps_and_rejects_broken_triples)
{
    RS::PresentationBalance balance;
    constexpr int64_t start = int64_t(1) << 55;
    balance.Record(start,start+3,start+16,1000);
    balance.Record(start+16,start+29,start+32,1000);
    CHECK(balance.samples == 2 && balance.firstMs == balance.secondMs);
    CHECK(balance.differenceMs == 20.0 && balance.peakDifferenceMs == 10.0);
    CHECK(balance.firstPeakMs == 13.0);
    balance.Record(start,start,start+16,1000);
    balance.Record(start,start+16,start+16,1000);
    CHECK(balance.samples == 4 && balance.differenceMs == 52.0 && balance.peakDifferenceMs == 16.0);
    balance.Record(0,8,16,1000);
    balance.Record(100,0,116,1000);
    balance.Record(100,108,0,1000);
    balance.Record(100,108,107,1000);
    balance.Record(100,100,100,1000);
    balance.Record(100,225,350,1000);
    balance.Record(100,108,116,0);
    CHECK(balance.samples == 4);
}

TEST(helper_latency_miss_spends_the_slot_on_rendered_output)
{
    using RS::PairAction;
    using RS::LatencySlot;
    CHECK(RS::AfterLatencyWait(true,false) == LatencySlot::Acquired);
    CHECK(RS::AfterLatencyWait(false,true) == LatencySlot::Waiting);
    CHECK(RS::AfterLatencyWait(false,false) == LatencySlot::Unavailable);
    CHECK(RS::PlanPair(true,false,false) == PairAction::Interpolate);
    CHECK(RS::PlanPair(true,true,false) == PairAction::LatencyMiss);
    CHECK(RS::PlanPair(true,true,true) == PairAction::Expired);
    CHECK(RS::PlanPair(true,false,true) == PairAction::Expired);
    CHECK(RS::PlanPair(false,true,false) == PairAction::RenderOnly);
    CHECK(RS::PlanPair(false,false,false) == PairAction::RenderOnly);
}

TEST(helper_pacing_skips_an_occluded_or_expired_first_flip)
{
    using RS::CanPaceAfterFlip;
    constexpr int64_t start = int64_t(1) << 55;
    CHECK(CanPaceAfterFlip(start,start,start,1000));
    CHECK(CanPaceAfterFlip(start,start+20,start+249,1000));
    CHECK(!CanPaceAfterFlip(start,0,start+30,1000));
    CHECK(!CanPaceAfterFlip(start,start+20,start+250,1000));
    CHECK(!CanPaceAfterFlip(start,start-1,start+30,1000));
    CHECK(!CanPaceAfterFlip(start,start+20,start+19,1000));
    CHECK(!CanPaceAfterFlip(0,0,0,1000));
}

TEST(helper_pacing_includes_the_second_latency_wait_and_limits_old_pairs)
{
    const int64_t start = int64_t(1) << 55;
    const auto delay = [&](int generated, int acquired, double target = 8.0) {
        return RS::RemainingPresentationDelay(target,start,start+generated,0,start+acquired,1000);
    };
    CHECK(delay(5,5) == 8.0);
    CHECK(delay(5,8) == 5.0);
    CHECK(delay(5,25) == 0.0);
    CHECK(delay(5,6,0.0) == 0.0);
    CHECK(delay(245,248) == 2.0);
    CHECK(delay(250,250) == 0.0);
    CHECK(delay(6,5) == 0.0);
    CHECK(delay(-1,5) == 0.0);
    CHECK(RS::RemainingPresentationDelay(8.0,start,start,0,start,0) == 0.0);
    // A six millisecond Present plus two milliseconds acquiring the
    // second slot covers the gap unless the GPU was still copying.
    CHECK(delay(5,13) == 0.0);
    CHECK(RS::RemainingPresentationDelay(8.0,start,start+5,start+12,start+13,1000) == 7.0);
    CHECK(RS::RemainingPresentationDelay(8.0,start,start+5,start+12,start+20,1000) == 0.0);
    CHECK(RS::RemainingPresentationDelay(8.0,start,start+5,start+4,start+13,1000) == 0.0);
    CHECK(RS::RemainingPresentationDelay(8.0,start,start+5,start+247,start+248,1000) == 2.0);
}

TEST(presentation_cadence_rejects_one_upload_spike_then_tracks_a_sustained_rate_change)
{
    RS::PresentationCadence timing;
    int64_t now = 100;
    timing.Advance(now,1000);
    auto add = [&](int elapsed) { timing.Advance(now += elapsed,1000); };
    for (int i = 0; i < 5; ++i) add(16);
    add(172);
    CHECK(timing.milliseconds == 16.0);
    add(16);
    add(16);
    CHECK(timing.milliseconds == 16.0);
    add(40);
    add(40);
    CHECK(timing.milliseconds == 28.0);
    add(40);
    CHECK(timing.milliseconds == 34.0);
    add(16);
    add(16);
    CHECK(timing.milliseconds < 26.0);
}

TEST(provider_pacing_uses_repeated_jumps_and_releases_after_two_quiet_windows)
{
    RS::SwapChainCadence cadence;
    int64_t now = 100;
    cadence.Advance(now,1000,false);
    auto add = [&](int dt) { return cadence.Advance(now += dt,1000,false); };
    CHECK(!add(16));
    for (int i = 0; i < 12; ++i) CHECK(!add(i == 3 ? 140 : 16));
    for (int i = 0; i < 12; ++i) add(i % 2 ? 16 : 34);
    CHECK(cadence.variable);
    for (int i = 0; i < 23; ++i) CHECK(add(16));
    CHECK(!add(16));
    for (int i = 0; i < 12; ++i) add(i % 2 ? 16 : 34);
    CHECK(cadence.variable);
    CHECK(!add(250) && !cadence.samples && !cadence.previous);
    CHECK(!cadence.Advance(now+5,1000,true));
    CHECK(!cadence.Advance(0,1000,false));
}

TEST(provider_cadence_ignores_its_own_wait_variation)
{
    RS::SwapChainCadence cadence;
    int64_t now = 100;
    for (unsigned i=0;i<30;++i)
    {
        CHECK(!cadence.Advance(now,1000,false));
        const int wait = i%2 ? 18 : 0;
        cadence.FinishPair(now+5,now+7,now+10,now+10+wait);
        now += 16+wait;
    }
    cadence.FinishPair(now,now,0,now);
    CHECK(!cadence.last && !cadence.displayTicks);
    RS::DisplayBreakdown d;
    d.Record(100,115,146,150,152,158,160,1000);
    CHECK(d.slow == 1 && d.longest[1] == 1 && d.peakMs == 60.0);
    CHECK(d.peak[0] == 15 && d.peak[1] == 31 && d.peak[2] == 4 && d.peak[3] == 4 && d.peak[4] == 6);
    d.Record(100,115,0,150,152,158,160,1000);
    d.Record(100,115,146,150,152,158,350,1000);
    CHECK(d.samples == 1);
}

TEST(presentation_tail_keeps_report_boundaries_but_excludes_hitches_across_pauses)
{
    RS::PresentationIntervals intervals;
    int64_t now = 100;
    intervals.Record(now,1000,1);
    for (int i = 0; i < 100; ++i)
        intervals.Record(now += i < 95 ? 16 : i < 99 ? 50 : 100,1000,1);
    const auto tail = intervals.Percentiles();
    CHECK(tail.p95 == 16.f && tail.p99 == 50.f);
    CHECK(intervals.over50 == 5 && intervals.over100 == 1);
    CHECK(intervals.jumps == 2 && intervals.pairs == 99);
    intervals = intervals.NextReport();
    CHECK(!intervals.Percentiles().p95 && !intervals.pairs);
    intervals.Record(now += 16,1000,1);
    CHECK(intervals.pairs == 1 && intervals.differences == 84.0);
    intervals.Record(now += 300,1000,1);
    intervals.Record(now += 60,1000,1);
    CHECK(intervals.pairs == 1 && intervals.gaps == 1);
}

TEST(presentation_cadence_restarts_after_a_cut_pause_or_invalid_interval)
{
    RS::PresentationCadence timing;
    const int64_t start = int64_t(1) << 55;
    timing.Advance(start,1000);
    CHECK(timing.milliseconds == 0.0);
    timing.Advance(start+10,1000);
    timing.Advance(start+40,1000);
    CHECK(timing.milliseconds == 12.0);
    timing.Advance(start+60,1000,true);
    CHECK(timing.milliseconds == 0.0);
    timing.Advance(start+80,1000);
    CHECK(timing.milliseconds == 20.0);
    timing.Advance(start+330,1000);
    CHECK(timing.milliseconds == 0.0);
    timing.Advance(start+338,1000);
    CHECK(timing.milliseconds == 8.0);
    timing.Advance(start+338,1000);
    CHECK(timing.milliseconds == 0.0);
    timing.Advance(start+339,0);
    CHECK(timing.milliseconds == 0.0);
    timing = {};
    timing.Advance(start+380,1000);
    CHECK(timing.milliseconds == 0.0);
    timing.Advance(start+396,1000);
    CHECK(timing.milliseconds == 16.0);
}

TEST(helper_cadence_discards_a_stalled_rendered_frame_even_without_an_interpolation)
{
    constexpr int64_t start = int64_t(1) << 55;
    RS::PresentationCadence timing{start,16.0};
    timing.FinishFlip(0,start+15,start+249,1000);
    CHECK(timing.milliseconds == 16.0);
    timing.FinishFlip(0,start+15,start+250,1000);
    CHECK(!timing.last && !timing.milliseconds);
    // The following job was already queued before Present returned.
    timing.Advance(start+16,1000);
    CHECK(!timing.milliseconds);
    timing.Advance(start+32,1000);
    CHECK(timing.milliseconds == 16.0);
    // A prepared pair includes the time before the display request.
    timing.FinishFlip(start+10,start+40,start+260,1000);
    CHECK(!timing.last && !timing.milliseconds);
    timing.Advance(start+270,1000);
    timing.FinishFlip(0,0,start+271,1000);
    CHECK(!timing.last);
}

TEST(temporal_sdk_timing_resets_at_discontinuities_and_keeps_valid_intervals)
{
    for (float dt : {0.5f, 16.f, 200.f, 249.99f})
        for (bool cut : {false,true})
        {
            const auto timing = RS::ResolveTemporalTiming(dt,cut);
            CHECK(timing.milliseconds == dt && timing.reset == cut);
        }
    for (float dt : {0.f, -1.f, 250.f, 1000.f, std::numeric_limits<float>::infinity(),
                     std::numeric_limits<float>::quiet_NaN()})
    {
        const auto timing = RS::ResolveTemporalTiming(dt,false);
        CHECK(timing.reset);
        CHECK(timing.milliseconds == 1000.f / 60.f);
        // A consecutive ID must not re-enable interpolation across a stall.
        RS::FramePreparation frame{20, false, false, true};
        frame.Begin(21,timing.reset);
        frame.ready = true;
        CHECK(frame.Consume(21));
        frame.Finish(true);
        CHECK(!frame.Interpolated());
    }
}

TEST(temporal_rotation_cuts_include_roll_and_ignore_axis_scale)
{
    double world[4][4] = {{2,0,0,0},{0,3,0,0},{0,0,0.5,0},{50,-20,0,1}};
    RS::CameraBasis first, next;
    CHECK(first.FromRows(world));
    CHECK(!first.RotationCut(first));
    // The view direction stays fixed for the entire roll.
    world[0][0] = 3; world[0][1] = 4;
    world[1][0] = -4; world[1][1] = 3;
    CHECK(next.FromRows(world));
    CHECK(!next.RotationCut(first));
    world[0][0] = world[1][1] = 0;
    CHECK(next.FromRows(world));
    CHECK(next.RotationCut(first));
    // A small turn between two rolled frames still reprojects.
    RS::CameraBasis rolled = next;
    world[0][0] = world[1][1] = -1;
    CHECK(next.FromRows(world));
    CHECK(!next.RotationCut(rolled));
    const double yaw[4][4] = {{0,0,-1,0},{0,1,0,0},{1,0,0,0},{0,0,0,1}};
    CHECK(next.FromRows(yaw));
    CHECK(next.RotationCut(first));
    world[2][2] = 0;
    CHECK(!next.FromRows(world));
    world[2][2] = std::numeric_limits<double>::infinity();
    CHECK(!next.FromRows(world));
}

TEST(temporal_rectangles_stay_inside_their_context)
{
    const RS::RenderDimensions size{1280, 800};
    CHECK(size.Contains(1280, 800));
    CHECK(size.Contains(853, 533));
    CHECK(!size.Contains(0, 800));
    CHECK(!size.Contains(1280, 0));
    CHECK(!size.Contains(1281, 799));
    CHECK(!size.Contains(1279, 801));
    CHECK(size.AcceptsOutput(0, 0, true));
    CHECK(size.AcceptsOutput(0, 0, false));
    CHECK(!size.AcceptsOutput(0, 800, true));
    CHECK(!size.AcceptsOutput(1280, 0, true));
    CHECK(size.AcceptsOutput(1280, 800, false));
    CHECK(size.AcceptsOutput(960, 600, true));
    CHECK(!size.AcceptsOutput(960, 600, false));
    CHECK(!size.AcceptsOutput(1280, 801, true));
    CHECK(!RS::RenderDimensions{}.AcceptsOutput(0, 0, true));
}

TEST(temporal_outputs_are_distinct_from_the_inputs_sampled_by_each_dispatch)
{
    uintptr_t slots[4]{};
    auto resource = [&](int slot) { return reinterpret_cast<ID3D12Resource*>(&slots[slot]); };
    RS::DX12::UpscaleInputs up{};
    up.color = resource(0);
    up.depth = resource(1);
    up.motion = resource(2);
    CHECK(!up.CanUpscale(false));
    up.output = resource(3);
    CHECK(up.CanUpscale(true));
    up.reactive = up.output;
    CHECK(!up.CanUpscale(true));
    CHECK(up.CanUpscale(false)); // DLSS does not bind FSR masks.
    up.reactive = nullptr;
    up.composition = up.output;
    CHECK(!up.CanUpscale(true));
    for (auto* input : {up.color,up.depth,up.motion})
    {
        up.output = input;
        CHECK(!up.CanUpscale(false));
        CHECK(!up.CanUpscale(true));
    }

    RS::DX12::FrameGenInputs prepare{}, generate{};
    prepare.hudLess = resource(0);
    generate.presentColor = resource(1);
    CHECK(!generate.CanGenerate(prepare.hudLess));
    generate.generatedOutput = generate.presentColor;
    CHECK(!generate.CanGenerate(nullptr));
    generate.generatedOutput = prepare.hudLess;
    CHECK(!generate.CanGenerate(prepare.hudLess));
    generate.generatedOutput = resource(2);
    CHECK(generate.CanGenerate(prepare.hudLess));
    CHECK(generate.CanGenerate(nullptr));
}

TEST(frame_generation_consumes_only_the_matching_preparation_once)
{
    RS::FramePreparation frame;
    CHECK(!frame.Consume(0));
    frame = { 0, true, true };
    CHECK(frame.Consume(0));
    CHECK(frame.reset);
    CHECK(!frame.Consume(0));

    const uint64_t id = (uint64_t(1) << 40) + 1;
    frame = { id, true, false };
    CHECK(!frame.Consume(1));
    CHECK(!frame.Consume(id));
    frame = { id + 1, false, false };
    CHECK(!frame.Consume(id + 1));
    frame = { id + 2, true, false };
    CHECK(frame.Consume(id + 2));
    CHECK(!frame.reset);
}

TEST(frame_generation_expires_after_consumption_before_sdk_dispatch)
{
    RS::FramePreparation frame{41, true, false};
    CHECK(frame.Consume(41));
    CHECK(!frame.ExpireBeforeDispatch(1000,1249,1000));
    CHECK(!frame.reset);
    CHECK(frame.ExpireBeforeDispatch(1000,1250,1000));
    CHECK(!frame.ExpireBeforeDispatch(1000,1251,1000));
    frame.Finish(true);
    CHECK(frame.reset && !frame.Interpolated());
    frame.Begin(42,false);
    frame.ready = true;
    CHECK(frame.Consume(42));
    CHECK(!frame.ExpireBeforeDispatch(1260,1261,1000));
    frame.Finish(true);
    CHECK(frame.Interpolated());
    frame.Begin(43,true);
    frame.ready = true;
    CHECK(frame.Consume(43));
    CHECK(!frame.ExpireBeforeDispatch(1280,1281,1000));
    CHECK(frame.reset);
}

TEST(swap_chain_generation_needs_a_dispatch_to_supply_history)
{
    using Dispatch = RS::GenerationDispatch;
    RS::FramePreparation frame;
    auto present = [&](uint64_t id, bool expectReset, Dispatch dispatch)
    {
        frame.Begin(id, false);
        CHECK(frame.reset == expectReset);
        frame.ready = true;
        CHECK(frame.Consume(id));
        frame.Finish(dispatch);
    };
    present(1, true, Dispatch::Reset);
    present(2, false, Dispatch::Skipped);
    CHECK(!frame.generated);
    present(3, true, Dispatch::Reset);
    present(4, false, Dispatch::Reset); // The SDK detected a late cut.
    CHECK(frame.reset && frame.generated && !frame.Interpolated());
    present(5, false, Dispatch::Interpolated);
    CHECK(frame.Interpolated());
    present(6, false, Dispatch::Failed);
    CHECK(!frame.generated);
    present(7, true, Dispatch::Reset);
}

TEST(frame_generation_restarts_after_a_skipped_or_failed_pair)
{
    RS::FramePreparation frame;
    auto submit = [&](uint64_t id, bool cut, bool lateCut, bool accepted)
    {
        frame.Begin(id, cut);
        CHECK(!frame.ready && !frame.Interpolated());
        frame.ready = true;
        CHECK(frame.Consume(id, lateCut));
        frame.Finish(accepted);
    };
    submit(0, false, false, true);
    CHECK(frame.reset && !frame.Interpolated());
    submit(1, false, false, true);
    CHECK(frame.Interpolated());
    submit(3, false, false, true);
    CHECK(frame.reset && !frame.Interpolated());
    submit(3, false, false, true);
    CHECK(frame.reset);
    submit(4, false, true, true);
    CHECK(frame.reset && !frame.Interpolated());
    submit(5, true, false, true);
    CHECK(frame.reset && !frame.Interpolated());
    submit(6, false, false, false);
    CHECK(!frame.reset && !frame.Interpolated());
    submit(7, false, false, true);
    CHECK(frame.reset);
    frame.Begin(8, false);
    frame.ready = true; // Submitted a real frame only.
    frame.Finish(false);
    CHECK(!frame.Consume(8));
    submit(9, false, false, true);
    CHECK(frame.reset);
    frame.Begin(10, false); // Prepare failed.
    submit(11, false, false, true);
    CHECK(frame.reset);
    frame.Begin(12, false);
    frame.ready = true;
    CHECK(!frame.Consume(13));
    submit(13, false, false, true);
    CHECK(frame.reset);
    submit(UINT64_MAX, false, false, true);
    submit(0, false, false, true);
    CHECK(frame.reset);
}

TEST(evaluate_hitches_include_consecutive_slow_frames_and_preserve_the_peak_scene)
{
    RS::EvaluateHitches h;
    CHECK(!h.Record(1,11,1000,{0,20,25,30,40,49}));
    CHECK(h.Record(2,12,1000,{50,80,81,82,84,100}));
    CHECK(h.Record(3,13,1000,{100,105,110,115,130,200}));
    CHECK(h.Record(4,14,1000,{200,205,206,270,271,275}));
    CHECK(!h.Record(5,15,1000,{275,320,301,325,330,375}));
    CHECK(h.samples == 4 && h.slow == 3 && h.severe == 1);
    CHECK(h.longest[0] == 1 && h.longest[2] == 1 && h.longest[4] == 1);
    CHECK(h.peakFrame == 3 && h.peakScene == 13 && h.peakTicks == 100);
}

TEST(evaluate_timestamps_keep_input_refinement_separate_from_sdk_prepare)
{
    using RS::EvaluateStages;
    for (bool split : {false,true})
        for (bool prepare : {false,true})
        {
            const uint32_t count = 3u + unsigned(split) + unsigned(prepare);
            const auto stages = EvaluateStages::Decode(count,split);
            CHECK(count <= EvaluateStages::MaxStamps);
            CHECK(stages.inputsReady == (split ? 2u : 1u));
            CHECK(stages.upscaled == stages.inputsReady + 1u);
            CHECK(stages.prepareStart == stages.upscaled);
            CHECK(stages.prepared == prepare);
            CHECK(stages.upscaled + unsigned(prepare) == count-1u);
            if (prepare)
            {
                const auto shadow = EvaluateStages::Decode(count+1,split,true);
                CHECK(count+1 <= EvaluateStages::MaxStamps);
                CHECK(shadow.inputsReady == stages.inputsReady);
                CHECK(shadow.upscaled == stages.upscaled);
                CHECK(shadow.prepareStart == shadow.upscaled + 1u);
                CHECK(shadow.prepared && shadow.prepareStart + 1u == count);
                CHECK(!EvaluateStages::Decode(count,split,true).inputsReady);
                CHECK(!EvaluateStages::Decode(count+2,split,true).inputsReady);
            }
        }
    CHECK(!EvaluateStages::Decode(2,false).inputsReady);
    CHECK(!EvaluateStages::Decode(3,true).inputsReady);
    CHECK(!EvaluateStages::Decode(5,false).inputsReady);
    CHECK(!EvaluateStages::Decode(6,true).inputsReady);
}

TEST(gpu_stage_timings_require_an_ordered_written_range)
{
    using RS::OrderedGpuTimestamps;
    constexpr uint64_t start = uint64_t(1) << 55;
    constexpr uint64_t stages[] = {start, start+1, start+1, start+5, start+4, start+10};
    CHECK(!OrderedGpuTimestamps(stages, 0));
    CHECK(!OrderedGpuTimestamps(stages, 1));
    CHECK(OrderedGpuTimestamps(stages, 2));
    CHECK(OrderedGpuTimestamps(stages, 4));
    CHECK(!OrderedGpuTimestamps(stages, 5));
    CHECK(!OrderedGpuTimestamps(stages, 6));
    constexpr uint64_t wrap[] = {UINT64_MAX, 0};
    CHECK(!OrderedGpuTimestamps(wrap, 2));
}

TEST(gpu_profile_averages_draws_and_timestamps_from_the_same_frames)
{
    RS::GpuProfileBlock<2> block;
    RS::GpuProfileFrame<2> frame;
    constexpr RS::GpuProfileMark marks[] = {{0,true},{1,true},{1,false},{0,false}};
    constexpr uint64_t ticks[] = {100,101,103,103,106,108};
    frame.draws[0] = 4;
    frame.primitives[0] = 500;
    frame.discard = true; // delayed readback from before a remote reset
    CHECK(!block.Add(frame,1000,ticks,marks,4));
    frame.discard = false;
    CHECK(!block.Add(frame,0,ticks,marks,4));
    constexpr uint64_t backwards[] = {100,101,103,102,106,108};
    constexpr uint64_t outside[] = {100,101,103,104,106,99};
    CHECK(!block.Add(frame,1000,backwards,marks,4));
    CHECK(!block.Add(frame,1000,outside,marks,4));
    CHECK(!block.samples && !block.duration && !block.ms[0] && !block.draws[0] && !block.primitives[0]);
    CHECK(block.Add(frame,1000,ticks,marks,4));
    CHECK(block.samples == 1 && block.duration == 8.0 && block.ms[0] == 5.0 && block.ms[1] == 0.0);
    CHECK(block.draws[0] == 4 && block.primitives[0] == 500);
    block = {}; // a normal report boundary retains the next pending frame
    frame.draws[0] = 2;
    CHECK(block.Add(frame,2000,ticks,marks,4));
    CHECK(block.samples == 1 && block.draws[0] == 2 && block.ms[0] == 2.5);
}

TEST(gpu_budget_window_compares_each_submission_with_its_own_target)
{
    RS::GpuBudgetWindow window{};
    window.Record(9.0,0.f,1.f);
    CHECK(!window.samples && window.MeanTarget() == 0. && window.MeanPressure() == 0.);
    window.Record(7.5,6.f,0.75f);
    window.Record(7.5,9.f,0.25f);
    window.Record(6.0,6.f,0.5f);
    CHECK(window.samples == 3 && window.over == 1);
    CHECK(window.minTarget == 6.f && window.maxTarget == 9.f);
    CHECK(window.MeanTarget() == 7. && window.MeanPressure() == 0.5);
    window = {};
    window.Record(4.0,5.f,0.f);
    CHECK(window.samples == 1 && !window.over);
    CHECK(window.minTarget == 5.f && window.maxTarget == 5.f);
    CHECK(window.MeanTarget() == 5. && window.MeanPressure() == 0.);
}

TEST(gpu_stage_queries_preserve_sparse_intervals_and_ignore_stale_tail)
{
    RS::GpuStageQueries<4> queries{};
    double sums[4]{};
    constexpr uint64_t ticks[] = {100, 103, 107, 101, 109};
    CHECK(!queries.Accumulate(ticks, 0.5, sums));
    CHECK(queries.Append(0) == 1);
    CHECK(queries.Append(4) == 0);
    CHECK(queries.Append(3) == 2);
    CHECK(queries.Accumulate(ticks, 0.5, sums));
    CHECK(sums[0] == 1.5 && sums[1] == 0 && sums[2] == 0 && sums[3] == 2.0);
    queries.count = 0;
    for (uint32_t i = 0; i < 4; ++i)
        CHECK(queries.Append(i) == i + 1);
    CHECK(queries.Append(0) == 0);
    CHECK(!queries.Accumulate(ticks, 0.5, sums));
    CHECK(sums[0] == 1.5 && sums[1] == 0 && sums[2] == 0 && sums[3] == 2.0);
}

TEST(async_gpu_timings_use_their_own_clock_and_active_sample_counts)
{
    RS::GpuStageAverages<2> window{};
    RS::GpuStageQueries<2> queries{};
    queries.Append(0);
    queries.Append(1);
    constexpr uint64_t both[] = {1000, 1002, 1010};
    window.Record(queries,both,4.0);
    constexpr uint64_t invalid[] = {1000, 1005, 1003};
    window.Record(queries,invalid,4.0);
    queries.count = 0;
    queries.Append(1);
    constexpr uint64_t fog[] = {9, 15};
    window.Record(queries,fog,0.0);
    window.Record(queries,fog,2.0);
    CHECK(window.samples[0] == 1 && window.Mean(0) == 0.5);
    CHECK(window.samples[1] == 2 && window.Mean(1) == 2.5);
    window = {};
    CHECK(window.samples[1] == 0 && window.Mean(1) == 0.0);
}

TEST(frame_pacing_matches_linear_interpolation_with_sparse_queries)
{
    constexpr size_t count = 128;
    std::array<uint32_t, count> draws{};
    std::array<uint64_t, count> times{};
    times[0] = uint64_t(1) << 55;
    for (size_t i = 1; i < count; ++i)
    {
        times[i] = times[i - 1] + (i % 5) * 400;
        draws[i] = draws[i - 1] + (i == count - 1 ? 3u : 32u);
    }
    for (size_t n = 3; n <= count; ++n)
    {
        RS::FrameTimeline<count> timeline;
        size_t reads = 0;
        auto read = [&](size_t i, uint64_t& time) { ++reads; time = times[i]; return true; };
        for (double fraction : {0.2, 0.7, 0.0, 0.5, 1.0})
        {
            double draw = -1;
            CHECK(timeline.DrawAt(draws, n, fraction, read, draw));
            if (fraction == 0.7) CHECK(reads <= 15);
            const double aim = fraction * double(times[n - 1] - times[0]);
            size_t end = 1;
            while (end < n - 1 && double(times[end] - times[0]) < aim) ++end;
            const double span = double(times[end] - times[end - 1]);
            const double part = span > 0 ? (aim - double(times[end - 1] - times[0])) / span : 0;
            CHECK(std::abs(draw - (draws[end - 1] + part * (draws[end] - draws[end - 1]))) < 1e-8);
        }
    }
}

TEST(immediate_gpu_prediction_starts_the_full_period_delay_at_the_game_flip)
{
    const uint64_t base = uint64_t(1) << 55;
    std::array<uint64_t,6> ticks{base,base+4,base+8,base+12,base+16,base+20};
    const std::array<uint32_t,6> draws{0,0,40,80,120,160};
    std::array<unsigned,6> reads{};
    bool pending = true;
    auto read = [&](size_t i, uint64_t& time)
    {
        ++reads[i];
        time = ticks[i];
        return !pending || i != 1;
    };
    RS::FrameTimeline<6> timeline;
    double draw = -1;
    CHECK(!timeline.DrawAt(draws,6,0.5,read,draw,1) && draw == -1);
    pending = false;
    // At 20 ms per frame, a generated flip at 4 ms needs the real one
    // at 14 ms, even though only 16 ms remain after the first flip.
    CHECK(timeline.DrawAt(draws,6,0.5,read,draw,1) && draw == 100.0);
    CHECK(timeline.DrawAt(draws,6,0.5,read,draw) && draw == 60.0);
    CHECK(timeline.DrawAt(draws,6,0.9,read,draw,1) && draw == 160.0);
    CHECK(timeline.DrawAt(draws,6,0.0,read,draw,1) && draw == 0.0);
    CHECK(reads[0] == 1 && reads[1] == 2 && reads[5] == 1);
    CHECK(!timeline.DrawAt(draws,6,0.5,read,draw,5));
    for (uint64_t invalid : {base-1,base+21})
    {
        timeline.Reset();
        ticks[1] = invalid;
        CHECK(!timeline.DrawAt(draws,6,0.5,read,draw,1));
    }
}

TEST(frame_pacing_uses_the_edges_of_a_long_draw_free_exchange)
{
    const uint64_t base = uint64_t(1) << 55;
    const std::array<uint64_t, 6> ticks{base,base+10,base+15,base+85,base+95,base+100};
    const std::array<uint32_t, 6> draws{0,255,318,318,348,356};
    std::array<unsigned, 6> reads{};
    auto read = [&](size_t i, uint64_t& time) { ++reads[i]; time = ticks[i]; return true; };
    RS::FrameTimeline<6> timeline;
    double draw = 0.0;
    CHECK(timeline.DrawAt(draws, 6, 0.2, read, draw) && draw == 318.0);
    CHECK(timeline.DrawAt(draws, 6, 0.5, read, draw) && draw == 318.0);
    CHECK(timeline.DrawAt(draws, 6, 0.7, read, draw) && draw == 319.0);
    CHECK(timeline.DrawAt(draws, 6, 0.85, read, draw) && draw == 319.0);
    CHECK(timeline.DrawAt(draws, 6, 0.9, read, draw) && draw == 333.0);
    CHECK(timeline.Fetch(2, read) && timeline.Fetch(3, read));
    CHECK(reads[2] == 1 && reads[3] == 1 && !timeline.Fetch(6, read));
    RS::DrawFreeInterval gap;
    CHECK(!gap.CanSplitPair(0.2,0.5));
    CHECK(gap.Observe(ticks[0],ticks[2],ticks[3],ticks[5]));
    CHECK(gap.CanSplitPair(0.2,0.5));
    CHECK(!gap.CanSplitPair(0.7,0.2) && !gap.CanSplitPair(0.1,0.1));
    CHECK(!gap.CanSplitPair(0.5,0.0));
    CHECK(!gap.Observe(10,9,12,15) && !gap.Observe(10,13,12,15));
    CHECK(!gap.Observe(10,11,16,15) && !gap.Observe(10,10,10,10));
    CHECK(gap.CanSplitPair(0.2,0.5));
    CHECK(gap.Observe(0,49,51,100));
    CHECK(gap.CanSplitPair(0.2,0.5));
    for (int i = 0; i < 4; ++i) CHECK(gap.Observe(0,49,51,100));
    CHECK(!gap.CanSplitPair(0.2,0.5));
}

TEST(frame_pacing_does_not_force_the_real_frame_at_an_early_exchange_exit)
{
    RS::DrawFreeInterval early;
    CHECK(early.Observe(0,5,50,100));
    CHECK(early.CanSplitPair(0.2,0.5));
    CHECK(!early.ReachesRenderedWindow(0.2,0.5));
    RS::DrawFreeInterval aligned;
    CHECK(aligned.Observe(0,15,65,100));
    CHECK(aligned.CanSplitPair(0.2,0.5));
    CHECK(aligned.ReachesRenderedWindow(0.2,0.5));
    // The clipped draw predictor must not shorten the presentation window.
    RS::DrawFreeInterval late;
    CHECK(late.Observe(0,65,99,100));
    CHECK(late.CanSplitPair(0.75,0.4));
    CHECK(!late.ReachesRenderedWindow(0.75,0.4));
}

TEST(frame_pacing_keeps_the_requested_gap_when_the_rendered_draw_is_clipped)
{
    RS::DrawFreeInterval gap;
    CHECK(gap.Observe(0,75,95,100));
    // The draw predictor caps 0.8 + 0.5 at 0.98. This exchange covers
    // the clipped distance, but only 40% of the requested delay.
    CHECK(!gap.CanSplitPair(0.8,0.5));
    CHECK(gap.CanSplitPair(0.8,0.18));
}

TEST(immediate_gpu_gap_allows_a_game_flip_at_the_start_of_the_recording)
{
    RS::PendingPresentation pending;
    RS::GpuPresentationGaps gaps;
    pending.Begin(false);
    uint64_t marker = 0;
    if (pending.ObserveGamePresent()) marker = 100;
    if (pending.ObserveGamePresent()) marker = 104; // nested swap chain
    gaps.Record(100,marker,110,120,1000,false,10.0,0.0);
    CHECK(gaps.samples == 1 && gaps.totalMs == 10.0);
    CHECK(gaps.error.absoluteMs == 0.0 && gaps.generatedFractionSum == 0.0);
}

TEST(frame_pacing_includes_late_pairs_without_spreading_flip_cost_over_draws)
{
    const uint64_t base = uint64_t(1) << 55;
    const std::array<uint64_t,4> ticks{base,base+5,base+15,base+20};
    const std::array<uint32_t,4> draws{0,100,300,300};
    auto read = [&](size_t i, uint64_t& time) { time = ticks[i]; return true; };
    RS::FrameTimeline<4> timeline;
    double draw = 0.0;
    CHECK(timeline.DrawAt(draws,4,0.5,read,draw) && draw == 200.0);
    CHECK(timeline.DrawAt(draws,4,0.9,read,draw) && draw == 300.0);

    RS::GpuPresentationGaps gaps;
    gaps.Record(base,base+5,base+10,base+20,1000,false,10.0,0.25);
    gaps.Record(base,base+5,base+20,base+20,1000,true,10.0,0.25);
    CHECK(gaps.samples == 2 && gaps.late == 1 && gaps.lateMs == 15.0);
    CHECK(gaps.minimumMs == 5.0 && gaps.maximumMs == 15.0 && gaps.totalMs == 20.0);
    // 5 ms early and 5 ms late look perfect in the mean.
    CHECK(gaps.error.targetMs == gaps.totalMs && gaps.error.absoluteMs == 10.0 && gaps.error.peakMs == 5.0);
    gaps.Record(base,base-1,base+10,base+20,1000,true,10.0,0.25);
    gaps.Record(base,base+8,base+7,base+20,1000,true,10.0,0.25);
    gaps.Record(base,base+8,base+21,base+20,1000,true,10.0,0.25);
    gaps.Record(base,base+8,base+9,base+20,0,true,10.0,0.25);
    CHECK(gaps.samples == 2 && gaps.late == 1 && gaps.totalMs == 20.0);
    CHECK(gaps.generatedFractionSum == 0.5 && gaps.generatedError.absoluteMs == 0.0);
    // A real zero-length gap is a useful bunching measurement.
    gaps.Record(base,base+10,base+10,base+20,1000,false,7.0,0.25);
    CHECK(gaps.samples == 3 && gaps.minimumMs == 0.0);
    CHECK(gaps.generatedFractionSum == 1.0 && gaps.generatedError.absoluteMs == 5.0);
    CHECK(gaps.generatedError.targetMs == 15.0 && gaps.generatedError.peakMs == 5.0);
    CHECK(gaps.error.targetMs == 27.0 && gaps.error.absoluteMs == 17.0 && gaps.error.peakMs == 7.0);
}

TEST(frame_pacing_reads_a_valid_clock_once_per_ring_slot_recording)
{
    RS::FrameTimeline<5> timeline;
    CHECK(!timeline.ValidCount(2) && timeline.ValidCount(3));
    CHECK(timeline.ValidCount(5) && !timeline.ValidCount(6));
    unsigned polls = 0;
    auto clock = [&] { return ++polls >= 2; };
    CHECK(!timeline.CheckClock(clock));
    CHECK(timeline.CheckClock(clock));
    CHECK(!timeline.Fetch(4, [](size_t, uint64_t&) { return false; }));
    CHECK(timeline.CheckClock(clock) && polls == 2);
    timeline.Reset();
    CHECK(timeline.CheckClock(clock) && polls == 3);
}

TEST(frame_pacing_rejects_missing_or_backwards_timestamps)
{
    RS::FrameTimeline<5> timeline;
    const std::array<uint32_t, 5> draws{0, 16, 32, 48, 64};
    std::array<uint64_t, 5> ticks{10, 11, 12, 13, 14};
    bool pending = true;
    std::array<unsigned, 5> reads{};
    auto read = [&](size_t i, uint64_t& t) { ++reads[i]; t = ticks[i]; return !pending || i != 2; };
    double draw = -1;
    CHECK(!timeline.DrawAt(draws, 5, 0.5, read, draw));
    CHECK(draw == -1);
    pending = false;
    CHECK(timeline.DrawAt(draws, 5, 0.5, read, draw) && draw == 32);
    CHECK(reads[0] == 1 && reads[4] == 1 && reads[2] == 2);
    timeline.Reset();
    ticks[2] = 15;
    CHECK(!timeline.DrawAt(draws, 5, 0.5, read, draw));
    CHECK(reads[0] == 2 && reads[4] == 2 && reads[2] == 3);
    CHECK(!timeline.DrawAt(draws, 2, 0.5, read, draw));
    CHECK(!timeline.DrawAt(draws, 6, 0.5, read, draw));
}

TEST(frame_generation_keeps_context_transfer_when_peak_metadata_is_missing)
{
    CHECK(RS::GenerationPeakNits(false,1000.f) == 0.f);
    CHECK(RS::GenerationPeakNits(true,750.f) == 750.f);
    for (float peak : {0.f, -1.f, std::numeric_limits<float>::infinity(),
                       std::numeric_limits<float>::quiet_NaN()})
    {
        CHECK(RS::GenerationPeakNits(false,peak) == 0.f);
        CHECK(RS::GenerationPeakNits(true,peak) == 1000.f);
    }
}

TEST(frame_generation_tracks_only_visible_display_transfer_changes)
{
    using Transfer = RS::DisplayTransfer;
    const auto sdr = Transfer::FromSettings(false,0,200.f,1000.f,0.8f);
    CHECK(!sdr.NeedsShader() && sdr.peak == 0.f && sdr.paperWhite == 0.f);
    CHECK(sdr == Transfer::FromSettings(false,0,250.f,800.f,0.4f));
    const auto gamma = Transfer::FromSettings(false,1,200.f,1000.f,0.8f);
    CHECK(gamma.NeedsShader() && gamma != sdr);
    const auto hdr = Transfer::FromSettings(true,1,200.f,1000.f,0.8f);
    CHECK(hdr != gamma && hdr.peak == 1000.f && hdr.rollOffStart == 1.f);
    CHECK(hdr == Transfer::FromSettings(true,1,200.f,1000.f,1.f));
    CHECK(hdr != Transfer::FromSettings(true,1,200.f,1000.f,0.1f));
    CHECK(hdr != Transfer::FromSettings(true,1,250.f,1000.f,0.8f));
    CHECK(hdr != Transfer::FromSettings(true,1,200.f,800.f,0.8f));
    CHECK(hdr != Transfer::FromSettings(true,2,200.f,1000.f,0.8f));
    const auto low = Transfer::FromSettings(true,0,300.f,100.f,0.5f);
    CHECK(low.NeedsShader() && low.peak == 300.f && low.rollOffStart == 0.5f);
}

TEST(frame_comparison_ignores_alpha_and_padding_and_detects_copies_and_blends)
{
    RS::FrameComparison<1,1> history;
    const auto observe = [&](uint32_t frame, uint8_t now, uint8_t generated, uint8_t hud, bool pair = true)
    {
        const uint8_t rows[24] = {
            now,now,now,255,1,2,3,4,
            hud,hud,hud,0,9,8,7,6,
            generated,generated,generated,127,11,12,13,14
        };
        return history.Observe(frame,rows,8,pair);
    };
    CHECK(observe(8,10,0,10).motion == 0.0);
    const auto blend = observe(9,30,20,30);
    CHECK(blend.motion == 20.0 && blend.hudFraction == 0.0 && !blend.lagAvailable);
    CHECK(blend.toPrevious == 0.5 && blend.toCurrent == 0.5 && blend.toBlend == 0.0);
    const auto copy = observe(10,50,30,45);
    CHECK(copy.lagAvailable && copy.toPrevious == 0.0 && copy.toCurrent == 1.0);
    CHECK(copy.toOlder == 1.0 && copy.olderToPrevious == 1.0 && copy.toGenerated == 0.5);
    CHECK(copy.hudFraction == 1.0);
    CHECK(observe(12,80,40,80).motion == 0.0);
    CHECK(!observe(13,100,90,100).lagAvailable);
    CHECK(observe(14,120,110,120,false).motion == 0.0);
    CHECK(!observe(15,140,130,140).lagAvailable);
    history.Reset();
    CHECK(!history.Consecutive(16));
    CHECK(observe(UINT32_MAX,200,0,200).motion == 0.0);
    CHECK(observe(0,201,201,201).toBlend == 0.0);
    history.Observe(1,nullptr,0,true);
    CHECK(!history.Consecutive(2));
}

TEST(effect_cache_checks_lengths_source_options_and_payload)
{
    namespace Cache = RS::EffectCache;
    const char data[] = "bytecode";
    Cache::Header header{ 1, sizeof(data), 42, 17, Cache::Hash(data, sizeof(data)) };
    constexpr auto bytes = sizeof(header) + sizeof(data);
    CHECK(header.Matches(42, 17, bytes));
    CHECK(!header.Matches(41, 17, bytes));
    CHECK(!header.Matches(42, 16, bytes));
    CHECK(!header.Matches(42, 17, bytes - 1));
    CHECK(!header.Matches(42, 17, bytes + 1));
    CHECK(header.checksum != Cache::Hash("bytec0de", sizeof(data)));
    header.version = 2;
    CHECK(!header.Matches(42, 17, bytes));
    header.version = 1;
    header.bytes = 0;
    CHECK(!header.Matches(42, 17, sizeof(header)));
    header.bytes = Cache::MaxBytes + 1;
    CHECK(!header.Matches(42, 17, sizeof(header) + header.bytes));
}

TEST(effect_cache_preserves_other_variants_and_unrelated_files)
{
    auto stale = [](std::wstring_view file) {
        return RS::EffectCache::Obsolete(file, L"SSR_", L"0123456789ABCDEF");
    };
    CHECK(stale(L"SSR_1111111111111111_0000000000000000.fxcache"));
    CHECK(stale(L"SSR_1111111111111111_0000000000000000.fxo"));
    CHECK(!stale(L"SSR_0123456789ABCDEF_1111111111111111.fxcache"));
    CHECK(!stale(L"AO_1111111111111111_0000000000000000.fxcache"));
    CHECK(!stale(L"SSR_1111111111111111_0000000000000000.fxcache.4.tmp"));
    CHECK(!stale(L"SSR_1111111111111111_000000000000000X.fxcache"));
    CHECK(!stale(L"SSR_notes.txt"));
}

TEST(occlusion_targets_limit_depth_mips_and_only_accumulate_gtao)
{
    using T = RS::OcclusionTargets;
    T::Options use{ true, false, true, true, false, 5, 3, 4 };
    const auto sao = T::Plan(1280, 800, use);
    CHECK(sao.Required(T::Depth) && sao.Required(T::Raw) && !sao.Required(T::Filter));
    CHECK(sao.Bytes(T::Depth) == 5456000);
    CHECK(sao.Bytes(T::Raw) == 640 * 400 && sao.Bytes(T::Filter) == sao.Bytes(T::Raw));
    CHECK(!sao.Bytes(T::History0) && !sao.Bytes(T::History1));
    use.gtao = true;
    const auto gtao = T::Plan(1280, 800, use);
    CHECK(gtao.size[T::Depth].levels == 4 && gtao.Bytes(T::Depth) == 5440000);
    CHECK(gtao.Bytes(T::History0) == 640 * 400 * 2 && gtao.size[T::History0] == gtao.size[T::History1]);
    use.blur = use.temporal = false;
    use.wide = true;
    const auto odd = T::Plan(1279, 799, use);
    CHECK(odd.Bytes(T::Depth) == (1279 * 799 + 639 * 399 + 319 * 199 + 159 * 99) * 4);
    CHECK(odd.Bytes(T::Raw) == 639 * 399 * 2 && !odd.Bytes(T::Filter) && !odd.Bytes(T::History0));
    use.half = false;
    use.maxLevels = 32;
    use.steps = 16;
    CHECK(T::Plan(1280, 800, use).size[T::Depth].levels == 5);
    CHECK(T::Plan(16, 1, use).Bytes(T::Depth) == (16 + 8) * 4);
    CHECK(T::Plan(1, 1, use).Bytes(T::Depth) == 4);
    CHECK(T::Plan(0, 1, use) == T{});
}

TEST(screen_handoff_keeps_fallback_targets_across_short_or_interrupted_runs)
{
    RS::ScreenTargetRetirement handoff;
    constexpr uint32_t limit = RS::ScreenTargetRetirement::RetireFrames;
    CHECK(!handoff.Observe(0));
    for (uint32_t frame = 1; frame < limit; ++frame)
    {
        CHECK(!handoff.Observe(frame));
        CHECK(!handoff.Observe(frame));
    }
    // A missed confirmation breaks the run. A busy guide can retry
    // immediately once the full uninterrupted run has elapsed.
    for (uint32_t frame = limit + 1; frame < 2 * limit; ++frame)
        CHECK(!handoff.Observe(frame));
    CHECK(handoff.Observe(2 * limit));
    CHECK(handoff.Observe(2 * limit + 1));
    CHECK(!handoff.Observe(2 * limit + 3));
    CHECK(!handoff.Observe(0));
    CHECK(!handoff.consecutive);
}

TEST(indirect_light_feedback_removes_the_gain_of_the_frame_that_lit_the_scene)
{
    using Settings = RS::IndirectLightSettings;
    Settings previous{4.f,4.f,1.f,4.f,0.5f,60.f};
    auto current = previous;
    CHECK(current == previous);
    current.intensity = 0.5f;
    CHECK(current != previous);
    CHECK(previous.intensity * (1.f - previous.ExcessFraction()) == 1.f);
    CHECK(current.ExcessFraction() == 0.f);
    CHECK(Settings{}.ExcessFraction() == 0.f);
    previous = current;
    current.rayLength = 2.f;
    CHECK(current != previous);
    CHECK(current.ExcessFraction() == previous.ExcessFraction());
}

TEST(screen_lighting_preserves_the_march_grid_and_uses_only_requested_targets)
{
    using T = RS::LightingTargets;
    T::Options use{};
    const auto full = T::Plan(1279, 799, use);
    CHECK(full.Required(T::Raw) && !full.Required(T::Filter));
    CHECK(full.Bytes(T::Raw) == 1279u * 799 * 8);
    CHECK(!full.Bytes(T::Full) && !full.Bytes(T::Filter) && !full.Bytes(T::History0) && !full.Bytes(T::History1));
    use.half = use.smoothing = use.temporal = true;
    const auto gi = T::Plan(1279, 799, use);
    CHECK(gi.size[T::Full] == full.size[T::Raw]);
    CHECK(gi.Bytes(T::Raw) == 639u * 399 * 8);
    use.scalar = true;
    const auto contact = T::Plan(1279, 799, use);
    for (auto slot : { T::Raw, T::Filter, T::History0, T::History1, T::Full })
    {
        CHECK(contact.size[slot].width == gi.size[slot].width);
        CHECK(contact.size[slot].height == gi.size[slot].height);
        CHECK(contact.Bytes(slot) * 4 == gi.Bytes(slot));
        CHECK(contact.size[slot] != gi.size[slot]);
    }
    CHECK(contact.size[T::Raw] == contact.size[T::Filter]);
    CHECK(contact.size[T::History0] == contact.size[T::History1]);
    CHECK(contact.size[T::History1] == contact.size[T::Raw]);
    CHECK(T::Plan(1, 1, use).Bytes(T::Raw) == 2);
    CHECK(T::Plan(1, 0, use) == T{});
}

TEST(fused_lighting_resumes_from_the_last_paired_output)
{
    using T = RS::LightingTargets;
    T::Pending pending;
    CHECK(!pending && pending.Source(0) == T::Raw);
    pending = {T::Pending::Marched, true};
    CHECK(pending && pending.Source(1) == T::Raw);
    pending.stage = T::Pending::Filtered;
    CHECK(pending.Source(0) == T::Filter && pending.Source(1) == T::Filter);
    CHECK(pending.contactHistory);
    // A previous contact-only frame can put the two histories out of phase.
    pending.stage = T::Pending::Accumulated;
    CHECK(pending.Source(0) == T::History0 && pending.Source(1) == T::History1);
    pending = {};
    CHECK(!pending && !pending.contactHistory && pending.Source(1) == T::Raw);
}

TEST(screen_reflection_targets_follow_the_pass_grid_and_share_the_half_trace)
{
    using T = RS::ReflectionTargets;
    T::Options use{};
    use.half = use.guide = use.halfDepth = use.temporal = true;
    const auto half = T::Plan(1279, 799, use);
    CHECK(half.Half());
    CHECK(half.size[T::Trace].width == 639 && half.size[T::Trace].height == 399);
    CHECK(half.size[T::HalfResolve] == half.size[T::Trace]);
    CHECK(half.Bytes(T::HalfGuide) == 0);
    CHECK(half.Bytes(T::MarchDepth) == 639u * 399 * 4);
    CHECK(half.Bytes(T::Distance) == 639u * 399 * 8);
    CHECK(half.size[T::History0] == half.size[T::History1]);
    use.half = false;
    const auto full = T::Plan(1279, 799, use);
    CHECK(!full.Half());
    CHECK(full.size[T::HalfGuide] == half.size[T::Trace]);
    CHECK(full.size[T::History0] == full.size[T::Trace]);
    CHECK(full.Bytes(T::Trace) == 1279u * 799 * 8);
    CHECK(T::Plan(1, 1, use).Bytes(T::HalfGuide) == 8);
    CHECK(T::Plan(0, 1, use) == T{});
}

TEST(screen_reflection_guide_retirement_follows_the_previous_allocation)
{
    using T = RS::ReflectionTargets;
    T::Options use{};
    use.guide = true;
    const auto full = T::Plan(1279, 799, use);
    use.half = true;
    const auto half = T::Plan(1279, 799, use);
    CHECK(full.GuideSlot() == T::HalfGuide);
    CHECK(half.GuideSlot() == T::Trace);
    CHECK(full.ReplacesGuide(half));
    CHECK(half.ReplacesGuide(full));
    CHECK(!T{}.ReplacesGuide(half));
    CHECK(full.ReplacesGuide({}));
    CHECK(half.ReplacesGuide({}));
    use.smoothing = true;
    CHECK(!half.ReplacesGuide(T::Plan(1279, 799, use)));
    CHECK(half.ReplacesGuide(T::Plan(1280, 800, use)));
    use.half = false;
    use.guide = false;
    CHECK(full.ReplacesGuide(T::Plan(1279, 799, use)));
}

static uint64_t ScreenBytes(const auto& plan)
{
    uint64_t total = 0;
    for (const auto& grid : plan.size) total += grid.Bytes();
    return total;
}

TEST(screen_lighting_storage_tracks_format_resolution_and_accumulation)
{
    using T = RS::LightingTargets;
    CHECK(ScreenBytes(T{}) == 0);
    T::Options use{ true, true, true, true };
    CHECK(ScreenBytes(T::Plan(1280, 800, use)) == 4096000);
    use.half = false;
    CHECK(ScreenBytes(T::Plan(1280, 800, use)) == 8192000);
    use.half = true;
    use.scalar = false;
    CHECK(ScreenBytes(T::Plan(1280, 800, use)) == 16384000);
    use.temporal = false;
    CHECK(ScreenBytes(T::Plan(1280, 800, use)) == 12288000);

    using AO = RS::OcclusionTargets;
    AO::Options ao{ true, false, true, true, false, 5, 3, 4 };
    CHECK(ScreenBytes(AO{}) == 0);
    CHECK(ScreenBytes(AO::Plan(1280, 800, ao)) == 5968000);
    ao.gtao = true;
    CHECK(ScreenBytes(AO::Plan(1280, 800, ao)) == 6976000);
}

TEST(screen_reflection_intermediate_bytes_are_bounded_by_the_selected_grid)
{
    using T = RS::ReflectionTargets;
    T::Options use{};
    use.half = use.guide = use.halfDepth = use.smoothing = use.glass = true;
    use.fallback = use.neighbours = use.distanceGate = use.temporal = true;
    constexpr uint64_t pixels = 1280u * 800u;
    CHECK(ScreenBytes(T{}) == 0);
    // Seven FP16 textures and one depth texture at half resolution.
    CHECK(ScreenBytes(T::Plan(1280, 800, use)) == pixels / 4 * (7 * 8 + 4));
    use.half = false;
    // The full-size trace needs a separate half-size guide for DXR.
    CHECK(ScreenBytes(T::Plan(1280, 800, use)) == pixels * 6 * 8 + pixels / 4 * (8 + 4));
    use.guide = false;
    CHECK(ScreenBytes(T::Plan(1280, 800, use)) == pixels * 6 * 8 + pixels / 4 * 4);
}

TEST(screen_reflection_distance_keeps_signed_half_precision_without_unused_channels)
{
    using T = RS::ReflectionTargets;
    T::Options use{};
    use.temporal = true;
    for (bool half : { false, true })
    {
        use.half = half;
        use.scalarDistance = false;
        const auto wide = T::Plan(1279, 799, use);
        use.scalarDistance = true;
        const auto scalar = T::Plan(1279, 799, use);
        const auto grid = scalar.size[T::Distance];
        CHECK(grid.format == RS::ScreenGrid::Format::R16F);
        CHECK(grid.width == scalar.size[T::Trace].width && grid.height == scalar.size[T::Trace].height);
        CHECK(ScreenBytes(wide) - ScreenBytes(scalar) == uint64_t(grid.width) * grid.height * 6);
        for (int i = 0; i < T::Count; ++i)
            if (i != T::Distance) CHECK(wide.size[i] == scalar.size[i]);
    }
    use.temporal = false;
    CHECK(!T::Plan(1280, 800, use).Bytes(T::Distance));
    use.neighbours = use.distanceGate = true;
    CHECK(T::Plan(1280, 800, use).Bytes(T::Distance) == 640 * 400 * 2);
}

TEST(screen_reflection_fill_uses_distance_without_temporal_and_shares_filter_storage)
{
    using T = RS::ReflectionTargets;
    T::Options use{};
    use.distanceGate = true;
    const auto bare = T::Plan(1280, 800, use);
    CHECK(!bare.Bytes(T::Fill) && !bare.Bytes(T::Distance) && !bare.Bytes(T::Filter));
    use.neighbours = true;
    const auto fill = T::Plan(1280, 800, use);
    CHECK(fill.Bytes(T::Fill) && fill.Bytes(T::Distance) && fill.Bytes(T::Filter));
    CHECK(!fill.Bytes(T::History0) && !fill.Bytes(T::History1));
    use.glass = use.smoothing = true;
    CHECK(fill == T::Plan(1280, 800, use));
    use.neighbours = false;
    use.fallback = true;
    const auto fallback = T::Plan(1280, 800, use);
    CHECK(fallback.Bytes(T::Fill) && !fallback.Bytes(T::Distance));
}

#ifdef _WIN32
TEST(failed_evaluation_only_replaces_an_output_the_game_can_read)
{
    using UpscalerProtocol::FailedEvaluationOutput;
    using F = UpscalerProtocol::EvaluationFallback;
    CHECK(FailedEvaluationOutput(false,1280,800,1280,800) == F::Copy);
    CHECK(FailedEvaluationOutput(false,1919,1079,1919,1079) == F::Copy);
    CHECK(FailedEvaluationOutput(false,1919,1080,1920,1080) == F::Scale);
    CHECK(FailedEvaluationOutput(false,1920,1079,1920,1080) == F::Scale);
    // Dynamic resolution can move between scaling and an exact copy.
    CHECK(FailedEvaluationOutput(false,853,533,1280,800) == F::Scale);
    CHECK(FailedEvaluationOutput(false,1280,800,1280,800,true) == F::Scale);
    CHECK(FailedEvaluationOutput(true,1280,800,1280,800) == F::Skip);
    CHECK(FailedEvaluationOutput(true,853,533,1280,800) == F::Skip);
    CHECK(FailedEvaluationOutput(true,1280,800,1280,800,true) == F::Skip);
}

TEST(shared_texture_dimensions_distinguish_dynamic_inputs_and_display_outputs)
{
    using T = UpscalerProtocol::Texture;
    using UpscalerProtocol::TextureDimension;
    CHECK(TextureDimension(T::Depth,799,1080) == 799);
    CHECK(TextureDimension(T::RtReflection,799,1080) == 799);
    CHECK(TextureDimension(T::RtGlassReflection,799,1080) == 399);
    CHECK(TextureDimension(T::RtSsr,1,1080) == 1);
    CHECK(TextureDimension(T::RtEnvironment,799,1080) == UpscalerProtocol::EnvironmentSide);
    for (auto texture : {T::Output,T::Generated,T::Present,T::HudLess})
        CHECK(TextureDimension(texture,799,1080) == 1080);
}

TEST(half_rate_environment_reuses_only_an_uploaded_capture_on_the_same_configuration)
{
    using UpscalerProtocol::ReuseEnvironment;
    CHECK(ReuseEnvironment(54, 54, 2.f, false));
    CHECK(ReuseEnvironment(54, 54, 3.f, false));
    CHECK(!ReuseEnvironment(54, 54, 1.f, false));
    CHECK(!ReuseEnvironment(54, 54, 4.f, false));
    CHECK(!ReuseEnvironment(54, 54, 2.f, true));
    CHECK(!ReuseEnvironment(54, 55, 2.f, false));
    CHECK(!ReuseEnvironment(0, 54, 2.f, false));
    CHECK(!ReuseEnvironment(0, 0, 2.f, false));
}

TEST(generation_output_skips_only_opted_in_reset_or_expired_copies)
{
    using Output = UpscalerProtocol::GenerationOutput;
    using UpscalerProtocol::NeedsGeneratedOutput;
    CHECK(NeedsGeneratedOutput(Output{}, true));
    CHECK(NeedsGeneratedOutput(Output::Always, true));
    CHECK(NeedsGeneratedOutput(Output::Always, false));
    CHECK(NeedsGeneratedOutput(Output::InterpolatedOnly, false));
    CHECK(!NeedsGeneratedOutput(Output::InterpolatedOnly, true));
    CHECK(NeedsGeneratedOutput(static_cast<Output>(2), true));
    // The pair is still fresh before the helper wait. A later Evaluate
    // must not replace its start time when the wait consumes the budget.
    constexpr int64_t start = 1000, frequency = 1000;
    CHECK(NeedsGeneratedOutput(Output::InterpolatedOnly,false,RS::FrameExpired(start,1249,frequency)));
    CHECK(!NeedsGeneratedOutput(Output::InterpolatedOnly,false,RS::FrameExpired(start,1250,frequency)));
    CHECK(!NeedsGeneratedOutput(Output::InterpolatedOnly,true,true));
    CHECK(NeedsGeneratedOutput(Output::Always,false,true));
    CHECK(NeedsGeneratedOutput(Output::Always,true,true));
}

TEST(diffuse_handoff_covers_sdk_and_submit_until_the_screen_serial_is_published)
{
    namespace F = RS::ReflectionFlags;
    using S = UpscalerProtocol::EvaluateStage;
    using UpscalerProtocol::ScreenSubmissionPending;
    constexpr auto requested = F::HistoryValid | F::DiffuseGI | F::AmbientOcclusion;
    const RS::ScreenHandoff last{100,50,requested};
    for (auto stage : {S::Pending,S::Scene,S::BeginFrame,S::Lighting,S::BackendWithScreen,S::SubmitWithScreen})
    {
        const bool pending = ScreenSubmissionPending(stage);
        CHECK(last.Select(101,51,50,requested,pending) == requested);
        CHECK(last.Select(101,51,50,F::DiffuseGI,pending) == 0u);
        CHECK(last.Select(102,52,50,requested,pending) == 0u);
        // The helper may publish between reading Progress and ScreenSerial.
        CHECK(last.Select(101,51,51,requested,pending,F::DiffuseGI) == (requested & ~F::DiffuseGI));
    }
    for (auto stage : {S::Backend,S::Submit,S::Finish,S::FinishWithoutScene,S::SceneReset})
        CHECK(last.Select(101,51,50,requested,ScreenSubmissionPending(stage)) == 0u);
}

TEST(reactive_handle_requires_host_opt_in_and_dlss_without_ray_targets_to_be_optional)
{
    using T = UpscalerProtocol::Texture;
    using B = UpscalerProtocol::Backend;
    using UpscalerProtocol::IsOptionalTexture;
    namespace C = UpscalerProtocol::ConfigureFlags;
    constexpr auto flags = C::OptionalReactive | C::EnhancedInputs | C::FrameGeneration;
    CHECK(IsOptionalTexture(T::Reactive, B::DLSS, flags));
    CHECK(IsOptionalTexture(T::Reactive, B::DLSS, flags | C::RayTracingSceneDebug));
    CHECK(!IsOptionalTexture(T::Reactive, B::DLSS, flags & ~C::OptionalReactive));
    CHECK(!IsOptionalTexture(T::Reactive, B::DLSS, flags | C::RayTracingReflections));
    CHECK(!IsOptionalTexture(T::Reactive, B::FSR, flags));
    CHECK(!IsOptionalTexture(T::Reactive, B::Native, flags));
    for (auto texture : {T::Color, T::Depth, T::Motion, T::Output})
        CHECK(!IsOptionalTexture(texture, B::DLSS, flags));
}

TEST(shared_ray_targets_reserve_only_enabled_consumers_across_visibility_changes)
{
    namespace C = UpscalerProtocol::ConfigureFlags;
    namespace F = RS::ReflectionFlags;
    namespace W = RS::WaterFlags;
    const auto world = C::RayTargetsFor(F::Reflections, 0);
    CHECK(world == C::RayTracingReflections);
    CHECK(C::RayTargetsFor(F::Reflections | F::ScreenAO | F::ScreenGI, 0) == world);
    const auto shadows = C::RayTargetsFor(F::SunShadows, 0);
    CHECK(shadows == (C::RayTracingReflections | C::OmitWorldReflections | C::OmitPreFog | C::RayTracingDiffuse));
    const auto water = C::RayTargetsFor(F::Fog, W::Reflection);
    CHECK(water == (C::RayTracingReflections | C::RayTracingWater | C::OmitWorldReflections));
    const auto fog = C::RayTargetsFor(F::Fog, W::Caustics);
    CHECK(fog == (water | C::OmitMaterial | C::OmitPreFog));
    CHECK(C::RayTargetsFor(F::DiffuseGI, 0) == (world | C::OmitWorldReflections | C::RayTracingDiffuse));
    const auto keep = C::RayTracingSceneDebug | C::FrameGeneration | C::DynamicResolution;
    CHECK(((fog | shadows | keep) & ~C::RayTargets) == keep);
}

TEST(renderer_screen_inputs_require_matching_guides_and_distinct_active_outputs)
{
    using namespace RenderScene::DX12;
    // Only pointer identity is inspected. No device or descriptors are needed.
    uintptr_t slots[8]{};
    auto resource = [&](int slot) { return reinterpret_cast<ID3D12Resource*>(&slots[slot]); };
    ScreenInputs inputs{};
    inputs.color = resource(0);
    inputs.depth = resource(1);
    inputs.normal = resource(2);
    CHECK(!inputs.Valid());
    inputs.specular = resource(3);
    CHECK(inputs.Valid());
    inputs.environment = resource(4);
    CHECK(!inputs.Valid());
    float view[8]{};
    inputs.environmentView = view;
    CHECK(inputs.Valid());

    Targets targets{1280,800,resource(5)};
    CHECK(targets.Valid(false));
    CHECK(!targets.Valid(true));
    targets.reflection = targets.hdr;
    CHECK(targets.Valid(false));
    CHECK(!targets.Valid(true));
    targets.reflection = resource(6);
    CHECK(targets.Valid(true));
    targets.glass = targets.reflection;
    CHECK(!targets.Valid(true));
    CHECK(targets.Compatible(inputs,false));
    targets.glass = targets.hdr;
    CHECK(!targets.Valid(true));
    CHECK(!targets.Valid(false));
    targets.glass = resource(7);
    CHECK(targets.Compatible(inputs,true));
    targets.reflection = nullptr;
    CHECK(targets.Compatible(inputs,false));
    CHECK(!targets.Compatible(inputs,true));
    targets.reflection = inputs.color;
    CHECK(targets.Compatible(inputs,false));
    CHECK(!targets.Compatible(inputs,true));
    inputs.motion = targets.glass;
    CHECK(!targets.Compatible(inputs,false));
    inputs.motion = nullptr;
    inputs.reactive = targets.hdr;
    CHECK(!targets.Compatible(inputs,false));
    targets.height = 0;
    CHECK(!targets.Valid(false));
}

TEST(renderer_active_rectangle_must_fit_full_and_half_size_targets)
{
    RenderScene::DX12::Targets targets{1281,801};
    CHECK(targets.Fits(1920,1080));
    CHECK(!targets.Fits(1280,801));
    CHECK(!targets.Fits(1281,800));
    CHECK(targets.Fits(640,400,true));
    CHECK(!targets.Fits(639,400,true));
    CHECK(!targets.Fits(640,399,true));
    targets.width = targets.height = 1;
    CHECK(targets.Fits(1,1,true));
    CHECK(!targets.Fits(0,1,true));
    CHECK(!targets.Fits(1,0,true));
}

TEST(scene_motion_reuse_advances_the_baseline_without_replaying_old_motion)
{
    using namespace DxrReflections;
    DxrScene::SceneMotionFrames frames{};
    frames.Built(27);
    frames.Reused(27);
    CHECK(frames.Current(27));
    frames.Reused(28);
    CHECK(!frames.Current(28));
    CHECK(frames.Consecutive(29));
    CHECK(!frames.Consecutive(30));
    frames.Built(UINT32_MAX);
    CHECK(frames.Consecutive(0));
    CHECK(!frames.Current(0));
    const auto guides = HasReceiverMotion | HasMaterialGuide;
    for (unsigned kind : {0u,DxrScene::MotionStationary,DxrScene::MotionReproject})
    {
        CHECK(CurrentInstanceMotion(guides,kind) == 0u);
        CHECK(CurrentInstanceMotion(guides | HasCurrentSceneMotion,kind) == kind);
    }
    CHECK(!CanVerifyReceiverMotion(HasCurrentSceneMotion));
}

TEST(scene_motion_distinguishes_stationary_matches_from_pose_and_rigid_changes)
{
    using namespace DxrScene;
    RenderScene::Instance old{};
    old.Transform[0][0] = old.Transform[1][1] = old.Transform[2][2] = 1.f;
    auto item = old;
    CHECK(InstanceMotionKind(item.Transform,old.Transform,0) == MotionStationary);
    CHECK(InstanceMotionKind(item.Transform,old.Transform,0x80000002u) == MotionStationary);
    CHECK(InstanceMotionKind(item.Transform,old.Transform,1u) == MotionReproject);
    item.Transform[2][3] = 0.000001f;
    CHECK(InstanceMotionKind(item.Transform,old.Transform,0) == MotionReproject);
    item = old;
    item.Transform[0][0] = -1.f;
    CHECK(InstanceMotionKind(item.Transform,old.Transform,0) == MotionReproject);
}

TEST(partial_object_motion_keeps_filtering_but_cannot_validate_a_static_receiver)
{
    namespace C = UpscalerProtocol::ConfigureFlags;
    namespace E = UpscalerProtocol::EvaluateFlags;
    using namespace DxrReflections;
    const unsigned configured = C::RayTargets | C::FrameGeneration | C::EnhancedInputs | C::GameFence;
    const unsigned partial = E::WithMotionCoverage(configured,true);
    CHECK((partial & E::PartialMotion) != 0u);
    CHECK((partial & configured) == configured);
    CHECK(E::WithMotionCoverage(partial,true) == partial);
    CHECK(E::WithMotionCoverage(partial,false) == configured);
    CHECK(E::WithMotionCoverage(0u,false) == 0u);

    const unsigned guides = HasReceiverMotion | HasMaterialGuide;
    CHECK(CanVerifyReceiverMotion(guides));
    CHECK(!CanVerifyReceiverMotion(HasMaterialGuide));
    CHECK(!CanVerifyReceiverMotion(guides | PartialReceiverMotion));
    CHECK(!CanReuseReceiverLighting(guides | PartialReceiverMotion));
    CHECK(CanReuseReceiverLighting(guides));
}

TEST(upscaler_packet_only_accepts_the_matching_response)
{
    namespace P = UpscalerProtocol;
    P::Shared packet{};
    packet.ResponseSerial = UINT32_MAX;
    CHECK(packet.ResponseFor(0) == P::Status::Pending);
    packet.LocalBudgetBytes = 8192ull << 20;
    packet.PublishResponse(P::Status::Ok, 0);
    CHECK(packet.ResponseFor(0) == P::Status::Ok);

    const auto configure = P::NextRequest(0);
    packet.PublishRequest(P::Command::Configure, configure);
    CHECK(packet.ReadRequest() == configure && packet.RequestCommand == P::Command::Configure);
    CHECK(packet.ResponseFor(configure) == P::Status::Pending);
    packet.PublishResponse(P::Status::Failed, configure);
    CHECK(packet.ResponseFor(configure) == P::Status::Failed);

    const auto evaluate = P::NextRequest(configure);
    packet.PublishRequest(P::Command::Evaluate, evaluate);
    CHECK(packet.ResponseFor(evaluate) == P::Status::Pending);
    packet.PublishResponse(P::Status::Ok, evaluate);
    CHECK(packet.ResponseFor(evaluate) == P::Status::Ok);
    CHECK(RS::SelectBlasBudgetMiB(0, packet.LocalBudgetBytes) == 768);
    CHECK(packet.ResponseFor(configure) == P::Status::Pending);
    CHECK(P::NextRequest(UINT32_MAX) == 1);
}

TEST(frame_generation_provider_accepts_either_external_upscaler)
{
    using UpscalerProtocol::CanOfferFrameGeneration;
    CHECK(CanOfferFrameGeneration(true, false, true));
    CHECK(CanOfferFrameGeneration(false, true, true));
    CHECK(CanOfferFrameGeneration(true, true, true));
    CHECK(!CanOfferFrameGeneration(false, false, true));
    CHECK(!CanOfferFrameGeneration(true, true, false));
}

TEST(frame_generation_rechecks_time_after_prepare_and_input_copies)
{
    UpscalerProtocol::GenerationRequests requests;
    const int64_t start = int64_t(1) << 55;
    constexpr int64_t frequency = 10000000;
    CHECK(requests.Submit(3,false,start,frequency));
    CHECK(!requests.NeedsReset(4,false,start + 160000,frequency));
    // A staged retry still belongs to the original preparation. Only the
    // successful submission moves the previous request's timestamp.
    CHECK(!requests.NeedsReset(4,false,start + 2499999,frequency));
    CHECK(requests.Submit(4,false,start + 2500000,frequency));
    CHECK(!requests.Submit(5,false,start + 2660000,frequency));
    CHECK(requests.NeedsReset(6,false,start + 5160000,frequency));
    CHECK(requests.Submit(6,true,start + 5170000,frequency));
    CHECK(requests.Submit(8,false,start + 5330000,frequency));
    CHECK(requests.Submit(9,false,start + 5330000,frequency));
    CHECK(requests.Submit(10,false,start + 5300000,frequency));
    CHECK(requests.Submit(11,false,start + 5460000,0));
    requests = {};
    CHECK(requests.Submit(12,false,start + 5620000,frequency));
    CHECK(!requests.Submit(13,false,start + 5780000,frequency));
}

TEST(frame_generation_resets_preparation_after_gaps_and_late_cuts)
{
    using UpscalerProtocol::NeedsGenerationReset;
    CHECK(NeedsGenerationReset(0,1,false));
    CHECK(!NeedsGenerationReset(1,2,false));
    CHECK(NeedsGenerationReset(2,2,false));
    CHECK(NeedsGenerationReset(2,4,false));
    CHECK(NeedsGenerationReset(4,5,true));
    CHECK(NeedsGenerationReset(0,5,false));
    CHECK(!NeedsGenerationReset(5,6,false));
}
#endif

// Keep the GPU switches aligned with the capture protocol.
static_assert(DxrReflections::DisableEmptySegments == RS::PerfDisable::EmptySegments);
static_assert(DxrReflections::DisableSort == RS::PerfDisable::Sort);
static_assert(DxrReflections::DisableSecondShadow == RS::PerfDisable::SecondShadow);
static_assert(DxrReflections::DisableSparseLights == RS::PerfDisable::SparseLights);
static_assert(DxrReflections::DisableFogLights == RS::PerfDisable::FogLights);
static_assert(DxrReflections::DisableFogBlockers == RS::PerfDisable::FogBlockers);
static_assert(DxrReflections::DisableFogFilter == RS::PerfDisable::FogFilter);
static_assert(DxrReflections::DisableResolveTile == RS::PerfDisable::ResolveTile);
static_assert(DxrReflections::DisableFilterTile == RS::PerfDisable::FilterTile);
static_assert(DxrReflections::DisableTemporalTile == RS::PerfDisable::TemporalTile);
static_assert(DxrReflections::DisableSignWeights == RS::PerfDisable::SignWeights);
static_assert(DxrReflections::DisableLightingStores == RS::PerfDisable::LightingStores);
static_assert(DxrReflections::DisableLightingTaps == RS::PerfDisable::LightingTaps);

TEST(water_wakes_keep_a_fixed_cadence_after_the_last_hull_leaves)
{
    RS::WaterWakeClock clock;
    auto first = clock.Advance(0u,true);
    CHECK(first.reset && first.sample);
    CHECK(!clock.Advance(0u,true).sample);
    unsigned samples = 0;
    for (unsigned time = 16; time <= 1008; time += 16)
    {
        const auto step = clock.Advance(time,true);
        CHECK(!step.reset);
        samples += step.sample;
    }
    CHECK(samples == 10u);
    CHECK(!clock.Advance(1099u,true).sample);
    // Continuity is measured from the last frame, not the last impulse.
    auto slow = clock.Advance(1599u,true);
    CHECK(!slow.reset && slow.sample);
    CHECK(!clock.Advance(1599u,true).sample);
    CHECK(clock.Advance(2100u,true).reset);
    CHECK(clock.Advance(100u,true).reset);
    CHECK(clock.Advance(100u,false).reset);
    CHECK(clock.Advance(0xfffffff0u,false).reset);
    auto wrapped = clock.Advance(84u,true);
    CHECK(!wrapped.reset && wrapped.sample);
}

TEST(wake_grid_retains_world_positions_across_shifts_and_substeps)
{
    using Field = RS::WaterWakeField;
    auto layer = std::make_unique<Field>(false,0u);
    const auto& grid = layer->grid;
    layer->Centre(0.f,0.f);
    layer->Advance(0u);
    CHECK(grid.UploadBytes() == 16u);
    layer->Push(0.f,0.f,0.06f,1.f);
    layer->Advance(16u);
    CHECK(grid.UploadBytes() == sizeof(Field::Grid));
    CHECK(grid.slope[48*96+47] == 0x8080u);
    uint32_t foam[288]{};
    layer->UpdateFoam(foam);
    CHECK((foam[24*6+3] & 15u) == 4u);
    layer->Advance(33u);
    const auto left = grid.slope[48*96+47];
    CHECK((left & 255u) < 128u);
    layer->Advance(49u);
    CHECK(grid.slope[48*96+47] == left);
    for (int dx : {2,-3,0})
        for (int dy : {-2,0,3})
        {
            layer->Centre(dx*Field::Cell,dy*Field::Cell);
            layer->Advance(50u);
            CHECK(grid.origin[0] == (dx-48)*Field::Cell);
            CHECK(grid.origin[1] == (dy-48)*Field::Cell);
            CHECK(grid.slope[(48-dy)*96+47-dx] == left);
        }
    layer->Centre(192.f,0.f);
    layer->Advance(51u);
    CHECK(grid.slope[48*96+47] == 0x8080u);
    layer->UpdateFoam(foam);
    for (auto word : foam) CHECK(word == 0u);
    layer->Advance(4500u);
    CHECK(grid.UploadBytes() == 16u);
    layer->Push(192.f,0.f,0.05f);
    layer->Advance(4500u);
    CHECK(grid.active && grid.slope[48*96+47] == 0x8080u);
}

TEST(spray_clusters_follow_wind_and_retire_after_the_last_drop)
{
    using namespace DxrReflections;
    const float calm[3]{}, wind[3]{1.f,0.f,2.f};
    for (bool hull : {false,true})
    {
        SprayCluster spray;
        spray.Launch(12.f,-7.f,103u,hull,0.5f);
        SprayCluster::Drops still{}, drift{};
        const float bound = spray.Sample(0.2f,0.16f,calm,still);
        CHECK(bound > 0.f && bound < 1.f);
        // Sorting moves the impulse and its cached launch velocities together.
        auto moved = spray;
        moved.Launch(12.f,-7.f,103u,hull,0.5f);
        const float radius = moved.Sample(0.2f,0.16f,wind,drift);
        for (unsigned k = 0; k < 6; ++k)
        {
            const auto& d = drift[k];
            CHECK(std::abs(d.x - still[k].x - 0.05f) < 1e-5f);
            CHECK(d.y == still[k].y && d.z == still[k].z);
            CHECK(d.opacity == 1.f && d.opacity == still[k].opacity);
            CHECK(std::sqrt(d.x*d.x+d.y*d.y+d.z*d.z) + SprayDropRadius(0.2f) <= radius);
        }
        // At this amplitude even the fastest drop lands before 400 ms.
        CHECK(spray.Sample(0.4f,0.045f,calm,still) == 0.f);
        for (const auto& d : still) CHECK(d.opacity == 0.f);
        CHECK(spray.Sample(0.8f,0.16f,calm,still) == 0.f);
    }
}

TEST(water_ripple_masks_cover_signed_wavefronts_at_grid_edges)
{
    using namespace DxrReflections;
    const auto young = RippleCells(12.f,RippleTravel(0.01f) + RippleHalfWidth);
    CHECK(young.first == 1 && young.last == 1);
    const auto pedestrian = RippleCells(12.f,RippleTravel(-1.39f) + RippleHalfWidth);
    CHECK(pedestrian.first == 1 && pedestrian.last == 1);
    const auto hull = RippleCells(12.f,RippleTravel(1.39f) + RippleHalfWidth);
    CHECK(hull.first == 0 && hull.last == 2);
    for (float center : {-6.f,-1.f,0.f,7.99f,8.f,127.f,255.99f,257.f,262.f})
        for (float age : {-1.39f,-0.01f,0.01f,0.6f,1.39f})
        {
            const float radius = RippleTravel(age) + RippleHalfWidth;
            const auto cells = RippleCells(center,radius);
            for (int i = 0; i < 32; ++i)
            {
                const bool overlap = center + radius >= i * RippleCellSize &&
                    center - radius < (i+1) * RippleCellSize;
                CHECK((cells.first <= i && i <= cells.last) == overlap);
            }
        }
}

TEST(water_blast_preserves_ring_spacing_in_both_wake_layers)
{
    using Field = RS::WaterWakeField;
    for (bool large : {false,true})
        for (bool extended : {false,true})
        {
            auto layer = std::make_unique<Field>(large,0u);
            layer->Centre(0.f,0.f);
            layer->PushBlast(0.f,0.f,extended);
            layer->Advance(large ? 100u : 33u);
            const auto& grid = layer->grid;
            CHECK(grid.active == 1.f);
            CHECK(std::abs(grid.scale * (large ? 2.5f : Field::Cell) - 1.f) < 1e-5f);
            // The ring two cells from the centre rises above the trough.
            CHECK((grid.slope[48*Field::Side+47] & 255u) > 128u);
            CHECK((grid.slope[48*Field::Side+51] & 255u) > 128u);
            uint32_t foam[288]{};
            layer->UpdateFoam(foam);
            CHECK((foam[24*6+3] != 0u) == (extended && !large));
        }
}

TEST(wake_lifetime_can_end_exactly_at_clock_wrap)
{
    auto layer = std::make_unique<RS::WaterWakeField>(true,0u-22000u);
    layer->Centre(0.f,0.f);
    layer->Push(0.f,0.f,0.04f);
    layer->Advance(0u-21900u);
    CHECK(layer->grid.active == 1.f);
    layer->Advance(0u);
    CHECK(layer->grid.active == 0.f);
}

TEST(reflected_water_light_needs_a_nearby_sunlit_plane)
{
    using DxrReflections::WaterBounceRange;
    using DxrReflections::WaterSourceOffset;
    CHECK(WaterBounceRange(0.4f,0.8f,1.f));
    CHECK(!WaterBounceRange(0.f,0.8f,1.f));
    CHECK(!WaterBounceRange(27.f,0.8f,1.f));
    CHECK(!WaterBounceRange(std::numeric_limits<float>::quiet_NaN(),0.8f,1.f));
    CHECK(!WaterBounceRange(1.f,0.16f,1.f));
    CHECK(!WaterBounceRange(1.f,0.8f,0.f));
    // A receiver two metres up sees the source 1.5 m towards the sun.
    CHECK(std::abs(2.f * WaterSourceOffset(0.6f,0.8f) - 1.5f) < 1e-6f);
    CHECK(WaterSourceOffset(-0.6f,0.8f) < 0.f);
}

TEST(water_fresnel_and_caustic_support_keep_the_physical_endpoints)
{
    using DxrReflections::WaterFresnel;
    using DxrReflections::WaterFocusPossible;
    CHECK(WaterFresnel(1.f) == 0.0204f);
    CHECK(std::abs(WaterFresnel(0.f)-1.f) < 1e-6f);
    for (unsigned i = 0; i < 32; ++i)
    {
        const float cosine = float(i)/32.f;
        const float expected = 0.0204f + 0.9796f*std::pow(1.f-cosine,5.f);
        CHECK(std::abs(WaterFresnel(cosine)-expected) < 1e-6f);
    }
    CHECK(WaterFocusPossible(0.f,3u));
    CHECK(!WaterFocusPossible(0.f,2u));
    CHECK(WaterFocusPossible(0.25f,2u));
    CHECK(!WaterFocusPossible(1.f,1u));
    CHECK(!WaterFocusPossible(2.f,0u));
    CHECK(WaterFocusPossible(2.01f,0u));
}

TEST(water_resolve_keeps_all_depth_supported_neighbours_at_the_trace_limit)
{
    using DxrReflections::WaterResolvePossible;
    CHECK(WaterResolvePossible(1.1f,1.f));
    CHECK(!WaterResolvePossible(1.13f,1.f));
    CHECK(WaterResolvePossible(168.f,160.f));
    CHECK(!WaterResolvePossible(169.f,160.f));
    for (float reach : {1.f,13.75f,25.f,88.f,160.f})
        for (int i = 0; i <= 256; ++i)
        {
            const float z = reach * (1.f + float(i) / 2048.f);
            const float band = (std::max)(0.12f,0.05f * z);
            if (z - reach < band) CHECK(WaterResolvePossible(z,reach));
        }
}

TEST(water_focus_only_adds_light_for_compressed_footprints)
{
    using DxrReflections::WaterConcentration;
    CHECK(WaterConcentration(1.f) == 0.f);
    CHECK(WaterConcentration(-1.5f) == 0.f);
    CHECK(WaterConcentration(0.f) == 1.f);
    CHECK(WaterConcentration(-0.25f) == WaterConcentration(0.25f));
    CHECK(WaterConcentration(0.25f) > WaterConcentration(0.75f));
    CHECK(WaterConcentration(0.75f) > 0.f);
}

TEST(water_motion_only_follows_an_isolated_reflection)
{
    using DxrReflections::WaterFollowsReflection;
    for (unsigned kind = 0; kind < 8; ++kind)
    {
        CHECK(WaterFollowsReflection(kind,0.8f,0.f) == (kind == 2u));
        CHECK(!WaterFollowsReflection(kind,0.45f,0.f));
        CHECK(!WaterFollowsReflection(kind,0.8f,0.01f));
    }
    CHECK(WaterFollowsReflection(2u,0.46f,0.009f));
}

TEST(water_history_separates_tracked_reflections_from_the_exposed_background)
{
    using DxrReflections::WaterHistoryFlags;
    using DxrReflections::WaterHistoryMatches;
    const unsigned tracked = WaterHistoryFlags(2u,false,true);
    CHECK(WaterHistoryMatches(tracked,tracked,true));
    for (unsigned kind = 0; kind < 8; ++kind)
    {
        const unsigned stationary = WaterHistoryFlags(kind,false,false);
        CHECK(stationary == (kind << 28u));
        CHECK(!WaterHistoryMatches(tracked,stationary,false));
        CHECK(!WaterHistoryMatches(stationary,tracked,false));
        for (bool dynamic : {false,true})
        {
            const unsigned rejected = WaterHistoryFlags(kind,true,dynamic);
            CHECK(((rejected >> 28u) & 1u) == (kind & 1u));
            CHECK(!WaterHistoryMatches(rejected,tracked,false));
            CHECK(!WaterHistoryMatches(rejected,stationary,false));
        }
    }
    const unsigned occluded = WaterHistoryFlags(3u,false,true);
    CHECK(WaterHistoryMatches(occluded,tracked,false));
    CHECK(!WaterHistoryMatches(occluded,tracked,true));
}

TEST(water_history_ignores_only_visibility_when_water_shadows_are_off)
{
    using DxrReflections::WaterHistoryMatches;
    for (unsigned a = 0; a < 16; ++a)
        for (unsigned b = 0; b < 16; ++b)
        {
            const unsigned last = (a << 28) | 0x1234u;
            const unsigned now = (b << 28) | 0x5abcdu;
            CHECK(WaterHistoryMatches(last,now,true) == (a == b));
            CHECK(WaterHistoryMatches(last,now,false) == ((a >> 1) == (b >> 1)));
        }
}

TEST(sharp_layer_eligibility_survives_signed_half_guide_encoding)
{
    for (unsigned code = 0; code < 255; ++code)
    {
        const float rough = float(code) / 255.f;
        const bool eligible = code < 51;
        CHECK(DxrReflections::SupportsSharpLayer(rough) == eligible);
        for (float tag : {rough,-rough,-1.f-rough})
        {
            const float stored = std::abs(RS::DecodeHalf(RS::PackHalfUV(tag)));
            CHECK(DxrReflections::SupportsSharpLayer(stored - std::floor(stored)) == eligible);
        }
    }
}

TEST(temporal_motion_reuses_rigid_mirror_projections_but_not_emitter_tags)
{
    using DxrReflections::ProjectsMirrorImage;
    using RasterHistory::ExportsHitMotion;
    for (unsigned code = 1; code < 255; ++code)
    {
        const float rough = float(code) / 255.f;
        for (float tag : {rough,-rough,-1.f-rough})
        {
            const float stored = RS::DecodeHalf(RS::PackHalfUV(tag));
            const float decoded = std::abs(stored) - std::floor(std::abs(stored));
            CHECK((decoded < RasterHistory::ReflectionMotionRange) == (code < 64));
            // Roughness codes 51..63 use the surface for history but still
            // need the mirror projection for the upscaler and FG.
            CHECK(ExportsHitMotion(5.f,decoded,stored < -1.f) == (tag > -1.f && code < 64));
            CHECK(!ExportsHitMotion(-1.f,decoded,stored < -1.f));
            CHECK(!ExportsHitMotion(0.f,decoded,stored < -1.f));
            CHECK(ProjectsMirrorImage(5.f,decoded,stored < -1.f) == (tag > -1.f && code < 51));
            CHECK(!ProjectsMirrorImage(-1.f,decoded,stored < -1.f));
            CHECK(!ProjectsMirrorImage(0.f,decoded,stored < -1.f));
        }
    }
}

TEST(mirror_history_compares_virtual_depth_in_the_previous_view)
{
    using DxrReflections::MatchesReflectionDepth;
    // The old eye ray has length 10 and view Z 8. Four metres to the
    // receiver and six metres of reflected travel give the same image.
    const float cosine = 8.f / 10.f;
    CHECK(MatchesReflectionDepth(3.2f,6.f,8.f,cosine));
    CHECK(!MatchesReflectionDepth(3.2f,6.f,8.f,1.f));
    CHECK(!MatchesReflectionDepth(4.2f,6.f,8.f,cosine)); // parallel receiver
    CHECK(!MatchesReflectionDepth(0.f,10.f,8.f,cosine)); // no receiver
    CHECK(MatchesReflectionDepth(3.2f,6.1f,8.f,cosine));
    CHECK(!MatchesReflectionDepth(3.2f,6.3f,8.f,cosine));
    // Surface history ignores signed tags and keeps its absolute tolerance.
    CHECK(MatchesReflectionDepth(1.07f,-2048.f,1.f,0.f));
    CHECK(!MatchesReflectionDepth(1.09f,-2048.f,1.f,0.f));
    CHECK(!MatchesReflectionDepth(1.f,3.f,4.f,std::numeric_limits<float>::quiet_NaN()));
}

TEST(reflection_fill_follows_the_closest_contributing_rigid_hit)
{
    using DxrReflections::FillMotionDonor;
    CHECK(FillMotionDonor(0.05f,0.f,0.f,0.f,0.f) == -1);
    CHECK(FillMotionDonor(1.f,0.f,0.92f,0.f,0.f) == 1);
    CHECK(FillMotionDonor(1.f,0.88f,1.12f,0.f,0.f) == -1);
    CHECK(FillMotionDonor(20.f,19.5f,20.5f,0.f,0.f) == 0);
    CHECK(FillMotionDonor(20.f,19.5f,20.5f,20.25f,22.f) == 2);
    CHECK(FillMotionDonor(20.f,0.f,0.f,0.f,19.25f) == 3);
    CHECK(FillMotionDonor(20.f,19.f,21.f,0.f,0.f) == -1);
}

TEST(reflection_sampling_retraces_untagged_emission_as_well_as_identified_lenses)
{
    using namespace DxrReflections;
    CHECK(EmissionHistory(-2.f)); // mixed layers, particles and reconstructed glow
    CHECK(EmissionHistory(-3.f));
    CHECK(EmissionHistory(-1024.f));
    CHECK(!EmissionHistory(-1.f)); // sky
    CHECK(!EmissionHistory(0.f));
    CHECK(!EmissionHistory(0.01f));
}

TEST(adaptive_reflection_contrast_uses_a_distinct_neighbour_at_the_border)
{
    using DxrReflections::ContrastNeighbour;
    CHECK(ContrastNeighbour(0u, 1u) == 0u);
    for (unsigned extent : {2u, 3u, 533u, 853u, 1280u})
        for (unsigned x = 0; x < extent; ++x)
        {
            unsigned next = ContrastNeighbour(x, extent);
            CHECK(next < extent);
            CHECK(next + 1u == x || next == x + 1u);
            if (x + 1u < extent) CHECK(next == x + 1u);
        }
}

TEST(screen_tiles_preserve_integer_mask_boundaries_at_every_render_extent)
{
    using DxrReflections::ScreenTileAxis;
    // The mapping is monotone. Check the first and last covered pixels
    // of each tile, including grids with more tiles than pixels.
    for (unsigned extent = 1; extent <= 16384; ++extent)
        for (unsigned tiles : {16u,36u,64u})
            for (unsigned t = 0; t < tiles; ++t)
            {
                const unsigned first = (t * extent + tiles - 1) / tiles;
                const unsigned end = ((t + 1) * extent + tiles - 1) / tiles;
                if (first == end) continue;
                CHECK(ScreenTileAxis(first,tiles,extent) == t);
                CHECK(ScreenTileAxis(end - 1,tiles,extent) == t);
            }
}

TEST(water_tile_state_is_disjoint_from_both_indirect_lists_at_dynamic_resolutions)
{
    using namespace DxrReflections;
    for (unsigned w : {1u,8u,16u,17u,853u,1280u,1920u})
        for (unsigned h : {1u,8u,16u,17u,533u,800u,1080u})
        {
            const unsigned reflection = (1u + (w-1u)/8u) * (1u + (h-1u)/8u);
            const unsigned water = (1u + (w-1u)/16u) * (1u + (h-1u)/16u);
            CHECK(WaterTileBase(w,h) == HeaderWords + 2u * GuideTiles + 2u * reflection);
            CHECK(WaterTileStateBase(w,h) == WaterTileBase(w,h) + water);
            CHECK(FillTileBase(w,h) == WaterTileStateBase(w,h) + water);
            CHECK(WorkListWords(w,h) == FillTileBase(w,h) + reflection);
            CHECK(WorkListWords(w,h) <= WorkListWords(1920u,1080u));
        }
}

TEST(dry_water_tiles_clear_each_destination_after_wet_frames_or_a_history_reset)
{
    using namespace DxrReflections;
    unsigned word = 0u, clears = 0u;
    bool wet[2]{true,true};
    for (unsigned frame = 1u; frame <= 14u; ++frame)
    {
        const bool occupied = frame == 5u || frame == 6u;
        const bool reset = frame == 1u || frame == 11u;
        if (reset) wet[0] = wet[1] = true;
        const unsigned prior = reset ? 0u : PreviousTileState(word,frame);
        word = NextTileState(prior,frame,occupied ? 1u : 0u,false,false);
        if (occupied) wet[frame & 1u] = true;
        else if (ClearedTileHistories(prior) < 2u)
        {
            ++clears;
            wet[frame & 1u] = false;
        }
        CHECK(wet[frame & 1u] == occupied);
    }
    CHECK(clears == 6u);
}

TEST(inactive_reflection_tiles_clear_both_histories_before_skipping_stores)
{
    using namespace DxrReflections;
    for (bool trackAge : {false,true})
    {
        unsigned word = 0u;
        // Cross the frame stamp wrap while the tile is empty.
        unsigned frame = 0x003ffffeu;
        for (unsigned empty = 0; empty < 5; ++empty, ++frame)
        {
            const unsigned prior = PreviousTileState(word,frame);
            CHECK(ClearedTileHistories(prior) == (empty < 2u ? empty : 2u));
            word = NextTileState(prior,frame,0u,trackAge,true);
            CHECK((word & 255u) == 0u);
        }
        CHECK(PreviousTileState(word,frame + 1u) == 0u);
        // An active tile must invalidate both clears even with age tracking off.
        word = NextTileState(PreviousTileState(word,frame),frame,1u,trackAge,true);
        CHECK(ClearedTileHistories(PreviousTileState(word,frame + 1u)) == 0u);
        CHECK((word & 255u) == (trackAge ? 1u : 0u));
    }
}

TEST(reflection_tile_age_and_coarse_flag_are_independent_of_idle_clears)
{
    using namespace DxrReflections;
    unsigned word = NextTileState(0u,0u,0u,true,true);
    for (unsigned frame = 1u; frame <= 132u; ++frame)
    {
        word = NextTileState(PreviousTileState(word,frame),frame,1u,true,true);
        CHECK((word & 127u) == (frame < 127u ? frame : 127u));
        CHECK(bool(word & 128u) == (frame >= 6u));
        CHECK(ClearedTileHistories(PreviousTileState(word,frame + 1u)) == 0u);
    }
    const unsigned prior = PreviousTileState(word,133u);
    CHECK((NextTileState(prior,133u,5u,true,true) & 255u) == 127u);
    CHECK((NextTileState(prior,133u,1u,true,false) & 255u) == 127u);
    CHECK((NextTileState(prior,133u,3u,true,true) & 255u) == 0u);
}

TEST(indirect_tiles_cover_the_list_without_padding_small_dispatches)
{
    using namespace DxrReflections;
    for (unsigned count : {0u,1u,255u,256u,257u,16000u,65535u,65536u,65537u,129600u,4194304u})
    {
        const auto w = TileDispatchWidth(count);
        const auto h = TileDispatchHeight(count);
        CHECK(w <= 65535u && h <= 65535u);
        CHECK(w*h >= count && w*h-count < TileRowPitch);
        if (count <= 65535u) CHECK(w*h == count);
        if (!count) continue;
        CHECK(TileListIndex((count-1)%w,(count-1)/w) == count-1);
        if (h > 1) CHECK(TileListIndex(0,1) == w);
    }
}

TEST(reflection_tiles_load_each_border_texel_once_without_overwriting_centres)
{
    for (unsigned radius : {1u,2u})
    {
        const unsigned width = 8u + 2u * radius;
        unsigned visits[12][12]{};
        for (unsigned i = 0; i < width * width - 64u; ++i)
        {
            const auto tap = DxrReflections::ReflectionBorder(i,radius);
            CHECK(tap.x < width && tap.y < width);
            if (tap.x < width && tap.y < width) ++visits[tap.y][tap.x];
        }
        for (unsigned y = 0; y < width; ++y)
            for (unsigned x = 0; x < width; ++x)
            {
                const bool centre = x >= radius && x < radius + 8u && y >= radius && y < radius + 8u;
                CHECK(visits[y][x] == (centre ? 0u : 1u));
            }
    }
}

TEST(reflection_filter_decodes_every_potential_spatial_normal)
{
    using namespace DxrReflections;
    CHECK(!SpatialNormalNeeded(0.1f));
    CHECK(SpatialNormalNeeded(0.15f));
    for (unsigned tap = 1; tap < 255; ++tap)
    {
        const float rough = RS::DecodeHalf(RS::PackHalfUV(float(tap) / 255.f));
        CHECK(!SpatialNormalNeeded(-rough));
        CHECK(!SpatialNormalNeeded(-1.f - rough));
        for (unsigned centre = 1; centre < 255; ++centre)
        {
            const float receiver = RS::DecodeHalf(RS::PackHalfUV(float(centre) / 255.f));
            if (receiver >= SpatialRoughness && std::abs(rough - receiver) <= SpatialRoughnessTolerance)
                CHECK(SpatialNormalNeeded(rough));
        }
    }
}

TEST(reflection_filter_loads_the_entire_kernel_for_each_spatial_lane)
{
    using DxrReflections::FilterBorderMask;
    using DxrReflections::FilterTapMask;
    using DxrReflections::ReflectionBorder;
    // Test a single active lane at a time. The combined mask can only
    // add taps. Partial tiles also need initialized, zeroed outside taps.
    for (unsigned y = 0; y < 8; ++y)
        for (unsigned x = 0; x < 8; ++x)
        {
            const unsigned footprint = FilterBorderMask(x,y);
            bool loaded[12][12]{};
            for (unsigned i = 0; i < 80; ++i)
            {
                const auto tap = ReflectionBorder(i,2u);
                const unsigned required = FilterTapMask(tap.x,tap.y);
                if (tap.x < 12 && tap.y < 12)
                    loaded[tap.y][tap.x] = (footprint & required) == required;
            }
            for (unsigned row = 0; row < 12; ++row)
                for (unsigned col = 0; col < 12; ++col)
                {
                    const bool border = col < 2 || row < 2 || col >= 10 || row >= 10;
                    const bool inside = col >= x && col <= x + 4 && row >= y && row <= y + 4;
                    CHECK(loaded[row][col] == (border && inside));
                }
        }
}

TEST(gi_tail_can_skip_probe_reads_below_the_detail_threshold)
{
    using DxrReflections::GiTailContributes;
    CHECK(GiTailContributes(0.0005f,1.f));
    CHECK(!GiTailContributes(0.00049f,1.f));
    for (float gain : {0.001f,0.01f,0.05f})
        for (float local : {0.f,0.001f,0.01f,0.02f,0.1f,1.5f})
            for (float estimate : {0.f,0.001f,0.1f,2.f})
            {
                const float detail = local > estimate ? local - estimate : 0.f;
                const bool accepted = GiTailContributes(local,gain) && GiTailContributes(detail,gain);
                CHECK(accepted == (detail * gain >= 0.0005f));
            }
}

TEST(gi_screen_filter_preserves_colour_boundaries_and_accepts_changes_in_brightness)
{
    using DxrReflections::GiChromaWeight;
    // A red centre and a white backing at equal depth. The four neighbours
    // should contribute less than the centre, even with full depth support.
    const float backing = GiChromaWeight(1.f,3.f,1.f);
    CHECK(backing > 0.33f && backing < 0.34f);
    CHECK(4.f * backing < 2.f);
    CHECK(GiChromaWeight(3.f,1.f,1.f) == backing);
    CHECK(GiChromaWeight(1.f,1.f,0.f) < 0.001f);
    CHECK(GiChromaWeight(0.f,0.f,0.f) == 1.f);
    CHECK(GiChromaWeight(0.f,1.f,0.f) == 1.f);
    CHECK(GiChromaWeight(1e-8f,1.f,0.f) > 0.99f);
    for (float scale : {0.015625f,0.5f,1.f,8.f})
    {
        CHECK(GiChromaWeight(3.f,3.f*scale*scale,3.f*scale) == 1.f);
        CHECK(GiChromaWeight(1.f,scale*scale,scale) == 1.f);
    }
}

TEST(gi_limits_coloured_bounces_without_brightening_neutral_sources)
{
    using namespace DxrReflections;
    CHECK(GiLimitedGain(0.f,0.f,1.f,GiIncidentLimit) == 1.f);
    CHECK(GiLimitedGain(1.25f,0.3f,1.f,GiIncidentLimit) == 1.f);
    CHECK(GiLimitedGain(6.f,6.f,1.f,GiIncidentLimit) == 0.25f);
    // Sunlit red sign at the shop window, in linear HDR.
    constexpr float r = 4.8555f, g = 0.99219f, b = 0.8916f;
    constexpr float luma = r*0.2126f + g*0.7152f + b*0.0722f;
    const float gain = GiLimitedGain(r,luma,1.f,GiIncidentLimit);
    CHECK(r*gain > GiIncidentLimit);
    CHECK(luma*gain < GiIncidentLimit);
    CHECK(std::abs(gain*(r + luma)*0.5f - GiIncidentLimit) < 1e-6f);
    // Reconnection can raise the selected path by up to 4x. Its stored
    // gain must respect the same colour response and the peak bound.
    for (float ratio : {0.f,0.0722f,0.2126f,0.7152f,1.f})
        for (float proposal : {0.f,0.125f,1.f,4.f})
        {
            const float scale = GiLimitedGain(r,r*ratio,proposal,GiBounceLimit);
            CHECK(scale >= 0.f && scale <= proposal);
            CHECK(r*scale <= MaxGiBouncePeak + 1e-6f);
            CHECK(r*ratio*scale <= GiBounceLimit + 1e-6f);
            if (ratio == 1.f)
                CHECK(std::abs(r*scale - (std::min)(r*proposal,GiBounceLimit)) < 1e-6f);
        }
}

TEST(gi_single_source_keeps_its_colour_across_the_screen_radiance_limit)
{
    using namespace DxrReflections;
    // A peak-limited tap must still reach the diffuse energy ceiling for
    // every hue. Otherwise the traced path could lose light at a handoff.
    CHECK(ScreenRadianceLimit * GiPeakWeight >= GiIncidentLimit);
    for (float peak : {1.f,8.f,16.f,65504.f})
        for (float ratio : {0.0722f,0.2126f,0.7152f,1.f})
        {
            const float capped = (std::min)(peak,ScreenRadianceLimit);
            const float direct = peak * GiLimitedGain(peak,peak*ratio,1.f,GiIncidentLimit);
            const float traced = capped * GiLimitedGain(capped,capped*ratio,1.f,GiIncidentLimit);
            CHECK(std::abs(direct-traced) < 1e-6f);
        }
}

TEST(gi_contact_boost_keeps_fresh_and_resampled_bounces_under_the_same_limit)
{
    using namespace DxrReflections;
    for (float attenuation : {0.f,0.12f,GiBounceGain,GiBounceGain*1.22f})
        for (float peak : {0.f,0.25f,1.4f,3.f,16.f})
            for (float ratio : {0.0722f,0.2126f,1.f})
            {
                const float luma = peak*ratio;
                const float gain = GiLimitedGain(peak,luma,attenuation,GiFreshLimit(attenuation));
                const float prior = GiLimitedGain(peak,luma,1.f,GiIncidentLimit)*attenuation;
                const float expected = GiLimitedGain(peak,luma,prior,GiBounceLimit);
                CHECK(std::abs(gain-expected) < 1e-6f);
                CHECK(peak*gain <= MaxGiBouncePeak + 1e-6f);
                if (peak <= 0.25f) CHECK(gain == attenuation);
                if (attenuation <= GiBounceGain) CHECK(std::abs(gain-prior) < 1e-6f);
            }
}

TEST(diffuse_octant_offsets_match_scalar_queues)
{
    auto check = [](const std::array<unsigned,8>& sizes) {
        unsigned words[2]{}, total = 0;
        for (unsigned i = 0; i < 8; ++i)
        {
            words[i/4] |= sizes[i] << ((i%4)*8);
            total += sizes[i];
        }
        unsigned before = 0;
        for (unsigned i = 0; i < 8; ++i)
        {
            const auto range = DxrReflections::DiffuseOctantRange(words[0],words[1],i);
            CHECK(range.count == total);
            CHECK(range.offset == before);
            before += sizes[i];
        }
    };
    check({});
    check({1,3,7,9,13,16,32,47});
    for (unsigned n : {64u,128u})
        for (unsigned i = 0; i < 8; ++i)
            for (unsigned j = 0; j < 8; ++j)
            {
                std::array<unsigned,8> sizes{};
                sizes[i] = n-1;
                ++sizes[j];
                check(sizes);
            }
}

TEST(gi_reconnections_use_the_stored_segment_and_normal_at_grazing_angles)
{
    using DxrReflections::GiProjectedGeometry;
    // +Z is stored as (512,512) in the two 10-bit octahedral fields.
    const float x = 512.f * (2.f / 1023.f) - 1.f;
    const float z = 1.f - 2.f*x;
    const float scale = 1.f / std::sqrt(2.f*x*x + z*z);
    const float dx = -1.f, dz = -0.001f;
    const float d2 = dx*dx + dz*dz;
    const float emitter = -(x*dx + z*dz)*scale;
    const float exact = GiProjectedGeometry(-dx,-dz,d2);
    const float stored = GiProjectedGeometry(-dx,emitter,d2);
    CHECK(stored / exact > 1.9f);
    // Reconstruct from the stored endpoint using the cosine formula.
    const float distance = std::sqrt(d2);
    const float reference = (-dx/distance)*(emitter/distance)/d2;
    CHECK(std::abs(reference/stored-1.f) < 1e-6f);
    CHECK(GiProjectedGeometry(2.f,2.f,4.f) == 0.25f);
    CHECK(GiProjectedGeometry(1.f,0.f,1.f) == 0.f);
    CHECK(GiProjectedGeometry(-1.f,-1.f,1.f) == 0.f);
    CHECK(GiProjectedGeometry(0.1f,0.1f,0.01f) == 0.f);
}

TEST(gi_reconnections_keep_the_exact_normal_bits_separate_from_age_and_count)
{
    using namespace DxrReflections;
    for (unsigned normal : {0u,1u,1023u,1024u,0x55555u,0xaaaaau,0xffc00u,0xfffffu})
        for (unsigned count : {1u,4u,7u,255u})
        {
            unsigned tag = GiReservoirTag(normal,0,count);
            for (unsigned age = 0; age < 16; ++age)
            {
                tag = GiReservoirTag(tag & GiNormalMask,age,count);
                CHECK((tag & GiNormalMask) == normal);
                CHECK(GiReservoirAge(tag) == age);
                CHECK(GiReservoirCount(tag) == count);
            }
        }
}

TEST(lighting_history_preserves_material_and_blocker_through_half_storage)
{
    using namespace DxrReflections;
    for (unsigned code = 0; code < 0x7c00u; ++code)
    {
        const float luma = RS::DecodeHalf(code);
        const unsigned bits = std::bit_cast<unsigned>(luma);
        const unsigned reference = LightingLumaBits(LightingHistoryWord(bits,0u));
        const float reconstructed = std::bit_cast<float>(reference);
        CHECK(std::abs(reconstructed-luma) <= (std::max)(0x1p-14f,0.004f*luma));
        for (unsigned category = 0; category < 8; ++category)
        {
            const float tagged = std::bit_cast<float>(LightingHistoryWord(bits,category));
            CHECK(std::isfinite(tagged) && tagged > 0.f);
            for (float sample : {tagged,-tagged})
            {
                const float stored = RS::DecodeHalf(RS::PackHalfUV(sample));
                CHECK(stored == sample);
                const unsigned word = std::bit_cast<unsigned>(stored);
                CHECK(LightingHistoryClass(word) == category);
                CHECK(LightingLumaBits(word) == reference);
            }
        }
    }
    CHECK(LightingHistoryWord(0x7f800000u,3u) == 0x7f800000u);
    CHECK(LightingHistoryWord(0x7fc00000u,5u) == 0x7f800000u);
}

TEST(temporary_diffuse_hits_never_publish_gi_history)
{
    using namespace DxrReflections;
    static_assert(RS::MaxInstances < 65536u);
    for (unsigned tag : {0u, InvalidDiffuseTag, ScreenDiffuseTag, ReusedDiffuseTag, NoLightingReceiverTag})
    {
        CHECK(GiReservoirCount(tag) == 0u);
        CHECK(InactiveDiffuseHit(tag) == (tag != 0u && tag != ScreenDiffuseTag));
    }
    CHECK(NoLightingReceiverTag != InvalidDiffuseTag && NoLightingReceiverTag != ReusedDiffuseTag);
    for (unsigned id : {0u, unsigned(RS::MaxInstances - 1u)})
        for (bool front : {false,true})
            for (bool local : {false,true})
            {
                const unsigned tag = DiffuseHitTag(id,front,local);
                CHECK(GiReservoirCount(tag) == 0u);
                CHECK(!InactiveDiffuseHit(tag));
                CHECK((tag & ScreenDiffuseTag) == 0u);
                CHECK((tag & 65535u) == id + 1u);
                CHECK(bool(tag & 65536u) == front);
                CHECK(bool(tag & DiffuseLocalPosition) == local);
            }
    // Octahedral normal and age can occupy all of the low 24 bits.
    CHECK(GiReservoirCount(0x00ffffffu) == 0u);
    CHECK(GiReservoirCount(0x01ffffffu) == 1u);
    CHECK(GiReservoirCount(0x07000000u) == 7u);
}

TEST(deferred_diffuse_preserves_local_material_and_motion_inputs)
{
    using namespace DxrScene;
    namespace S = RS::SurfaceFlags;
    namespace I = RS::InstanceFlags;
    CHECK(TopPlan::HitAttributes(false,I::StaticArchitecture,S::Opaque) == 0u);
    CHECK(TopPlan::HitAttributes(false,I::StaticProp,S::Opaque | S::FlakeFinish) == LocalHitPosition);
    // Transition coverage reuses the finish bit.
    constexpr auto fade = S::LodTransition | S::FlakeFinish;
    CHECK(TopPlan::HitAttributes(false,I::StaticProp,fade) == 0u);
    CHECK(TopPlan::HitAttributes(false,I::DynamicRigid,fade) == LocalHitPosition);
    CHECK(TopPlan::HitAttributes(true,I::DynamicSkinned,S::Skin) == LocalHitPosition);
    CHECK(TopPlan::HitAttributes(true,0,0) == LocalHitPosition);
}

TEST(gi_glossy_history_rows_do_not_alias_hits_or_exceed_the_pair_budget)
{
    using namespace DxrReflections;
    CHECK(GiStorageRows(640,400) == 900u);
    CHECK(GiStorageRows(2048,1280) == 2560u);
    CHECK(GiStorageRows(2048,1281) == 2562u);
    CHECK(GiStorageRows(4097,1) == 0u);
    CHECK(GiStorageRows(1,8192) == 16384u);
    for (unsigned h : {1u,2u,7u,8u,9u,799u,800u,801u})
    {
        const auto cells = (h+1u)/2u;
        CHECK(GlossyGiRow(h,0) == 2u*cells);
        CHECK(GlossyGiRow(h,cells-1)+1u == GiStorageRows(640,cells));
    }
}

TEST(scene_directional_light_weights_preserve_uniform_inputs_and_reject_stale_glints)
{
    using namespace DxrReflections;
    CHECK(ProbeFaceWeight(0.7f,0.7f) == 1.f);
    CHECK(ProbeFaceWeight(0.5f,0.7f) == 0.f);
    CHECK(ProbeFaceWeight(0.65f,0.7f) > 0.49f && ProbeFaceWeight(0.65f,0.7f) < 0.51f);
    CHECK(ProbeOpenness(0.f) > 0.f && ProbeOpenness(0.f) < ProbeOpenness(1.f));
    CHECK(ProbeOpenness(ProbeSpacing) == 1.f);
    CHECK(ViewHistoryTrust(1.f,0.f) == 1.f);
    CHECK(ViewHistoryTrust(0.99f,0.f) == 0.f);
    CHECK(ViewHistoryTrust(0.99f,0.6f) > 0.f);
    CHECK(ScreenCacheTrust(0,12,0.f) == 1.f);
    CHECK(ScreenCacheTrust(5,45,0.15f) == 0.f);
    CHECK(ScreenCacheTrust(5,45,0.9f) == 1.f);
    CHECK(ScreenCacheTrust(44,45,0.9f) > 0.f);
    CHECK(ScreenCacheTrust(45,45,0.9f) == 0.f);
}

TEST(gi_keeps_deferred_hits_when_only_one_texture_fits)
{
    using namespace DxrReflections;
    CHECK(GiBufferCount(640,400) == 2u);
    CHECK(GiBufferCount(2048,1280) == 2u); // exactly 160 MiB for the pair
    CHECK(GiBufferCount(2048,1281) == 1u);
    CHECK(GiBufferCount(2560,1440) == 1u);
    CHECK(GiBufferCount(4096,1280) == 1u);
    CHECK(GiBufferCount(4096,1281) == 0u);
    CHECK(GiBufferCount(4097,1) == 0u);
    CHECK(GiBufferCount(1,8193) == 0u);
    CHECK(GiBufferCount(0,400) == 0u);
    CHECK(!StoresGiReservoirs(0u));
    CHECK(StoresGiReservoirs(RasterGiSeed));
    CHECK(StoresGiReservoirs(RasterGiReuse));
    CHECK(!StoresGiReservoirs(RasterGiHitsOnly));
    for (bool valid : {false,true})
    {
        CHECK(DiffuseHistoryMode(false,valid,0u,false) == 0u);
        CHECK(DiffuseHistoryMode(true,valid,0u,false) == RasterGiHitsOnly);
        CHECK(DiffuseHistoryMode(true,valid,RS::ReflectionFlags::ScreenGI,false) == RasterGiHitsOnly);
    }
}

TEST(gi_coverage_counts_screen_entries_only_on_continuous_traced_frames)
{
    namespace F = RS::ReflectionFlags;
    constexpr auto traced = F::DiffuseGI | F::HistoryValid;
    constexpr auto mixed = traced | F::ScreenGI;
    DxrReflections::GiCoverageStats stats{};
    stats.Record({1,F::ScreenGI,traced});
    stats.Record({2,traced,0});
    stats.Record({3,mixed & ~F::HistoryValid,traced});
    stats.Record({4,mixed,mixed});
    stats.Record({5,mixed,0});
    CHECK(stats.traced == 4 && stats.mixed == 3 && !stats.entries);
    stats = {};
    stats.Record({303,mixed,traced});
    stats.Record({301,mixed,traced});
    stats.Record({302,traced,mixed});
    CHECK(stats.traced == 3 && stats.mixed == 2 && stats.entries == 2 && stats.firstEntry == 301);
}

TEST(dynamic_resolution_preserves_fixed_volume_history_and_reseeds_pixel_history)
{
    using namespace DxrReflections;
    namespace F = RS::ReflectionFlags;
    constexpr unsigned flags = F::HistoryValid | F::Probes | F::Fog;
    for (unsigned changed : {0u, F::ScreenAO, F::ScreenGI, F::ScreenAO | F::ScreenGI})
    {
        const auto resized = PlanLightingHistory(flags,true,false,changed);
        CHECK(resized.fixedGrids && !resized.pixels);
        CHECK(DiffuseHistoryMode(true,resized.pixels,changed) == RasterGiSeed);
        const auto stable = PlanLightingHistory(flags,true,true,changed);
        CHECK(stable.fixedGrids && stable.pixels);
    }
    for (bool sameRaster : {false,true})
    {
        const auto streaming = PlanLightingHistory(flags | F::ResetCache,true,sameRaster,0u);
        CHECK(streaming.fixedGrids && streaming.pixels == sameRaster);
        for (auto reset : {PlanLightingHistory(flags,false,sameRaster,0u),
                           PlanLightingHistory(flags & ~F::HistoryValid,true,sameRaster,0u),
                           PlanLightingHistory((flags & ~F::HistoryValid) | F::ResetCache,true,sameRaster,0u),
                           PlanLightingHistory(flags,true,sameRaster,F::Fog | F::ScreenAO),
                           PlanLightingHistory(flags,true,sameRaster,F::Probes)})
            CHECK(!reset.fixedGrids && !reset.pixels);
    }
}

TEST(gi_coverage_handover_reseeds_only_the_diffuse_reservoir)
{
    using namespace DxrReflections;
    namespace F = RS::ReflectionFlags;
    constexpr ScreenGiCoverage base{1.5f,60.f,4.f};
    constexpr unsigned traced = F::DiffuseGI | F::SunShadows;
    constexpr unsigned mixed = traced | F::ScreenGI;
    CHECK(DiffuseHistoryMode(false,true,0u) == 0u);
    CHECK(DiffuseHistoryMode(true,false,0u) == RasterGiSeed);
    CHECK(DiffuseHistoryMode(true,true,0u) == RasterGiReuse);
    CHECK(ChangedCoverage(mixed,traced,base,base) == F::ScreenGI);
    CHECK(ChangedCoverage(traced,mixed,base,base) == F::ScreenGI);
    CHECK(ChangedCoverage(mixed,mixed,base,base) == 0u);
    CHECK(ChangedCoverage(mixed | F::ScreenAO,mixed,base,base) == F::ScreenAO);
    CHECK(DiffuseHistoryMode(true,true,F::ScreenAO) == RasterGiReuse);
    CHECK(DiffuseHistoryMode(true,true,F::ScreenAO | F::ScreenGI) == RasterGiSeed);
    for (const auto next : {ScreenGiCoverage{0.5f,60.f,4.f}, ScreenGiCoverage{1.5f,30.f,4.f},
                            ScreenGiCoverage{1.5f,60.f,2.f}})
    {
        CHECK(ChangedCoverage(traced,traced,next,base) == 0u);
        const auto changed = ChangedCoverage(mixed,mixed,next,base);
        CHECK(changed == F::ScreenGI);
        CHECK(DiffuseHistoryMode(true,true,changed) == RasterGiSeed);
    }
}

TEST(gi_screen_coverage_scales_the_bounded_bounce)
{
    using namespace DxrReflections;
    CHECK(GiResidual(0.f,1.f,1.f,1.f) == 0.f);
    CHECK(GiResidual(1.f,1.f,1.f,1.f) == 1.f);
    CHECK(GiResidual(0.f,1.f,1.f,0.f) == 1.f);
    CHECK(GiResidual(0.f,0.f,1.f,1.f) == 1.f);
    CHECK(GiResidual(0.f,1.f,0.f,1.f) == 1.f);
    const float residual = GiResidual(0.5f,1.f,1.f,1.f);
    CHECK(residual == 0.25f);
    const float bright = 8.f;
    const float limited = bright * GiLimitedGain(bright,bright,1.f,GiIncidentLimit);
    CHECK(limited * residual == 0.375f);
}

TEST(adaptive_gi_keeps_the_candidate_budget_at_pressure_boundaries)
{
    using DxrReflections::GiCandidateCount;
    for (bool extended : {false,true})
        for (float pressure : {0.f,0.249f,0.25f,0.499f,0.5f,0.501f,0.749f,0.75f,1.f})
        {
            const unsigned base = pressure > 0.5f ? 1u : (extended && pressure < 0.25f ? 3u : 2u);
            const unsigned noisy = pressure < 0.75f ?
                std::max(base,extended && pressure < 0.5f ? 3u : 2u) : base;
            CHECK(GiCandidateCount(pressure,extended,false) == base);
            CHECK(GiCandidateCount(pressure,extended,true) == noisy);
            CHECK(noisy >= base);
        }
}

TEST(adaptive_gi_uses_variance_only_on_the_matching_receiver)
{
    using DxrReflections::UseGiVariance;
    CHECK(!UseGiVariance(true,0.f,-2.f)); // rejected depth
    CHECK(!UseGiVariance(true,0.f,0.949f));
    CHECK(!UseGiVariance(true,0.f,std::numeric_limits<float>::quiet_NaN()));
    CHECK(UseGiVariance(true,0.f,0.95f));
    CHECK(UseGiVariance(true,1.49f,1.f));
    CHECK(!UseGiVariance(true,1.5f,1.f));
    CHECK(!UseGiVariance(false,0.f,1.f));
}

TEST(lighting_history_matches_rotating_pixel_centres_and_odd_edges)
{
    using DxrReflections::LightingCoordinate;
    for (unsigned extent : {1u,2u,3u,4u,5u,799u,800u,1280u})
        for (unsigned offset : {0u,1u})
        {
            const unsigned last = (extent - 1u) / 2u;
            CHECK(LightingCoordinate(0.f,extent,offset) == 0.f);
            CHECK(LightingCoordinate(float(extent)-0.25f,extent,offset) == float(last));
            float previous = 0.f;
            for (unsigned cell = 0; cell <= last; ++cell)
            {
                const float centre = float((std::min)(cell*2u + offset,extent-1u)) + 0.5f;
                CHECK(LightingCoordinate(centre,extent,offset) == float(cell));
                if (cell)
                    CHECK(LightingCoordinate(0.5f*(previous+centre),extent,offset) == float(cell)-0.5f);
                previous = centre;
            }
        }
}

TEST(water_visibility_only_needs_in_bounds_taps_with_positive_weight)
{
    using DxrReflections::LightingCoordinate;
    // Test one axis at a time. Both factors must be positive for a
    // bilinear corner to contribute to the reflected sunlight.
    for (unsigned extent : {1u,2u,3u,4u,5u,533u,800u,853u,1280u,16384u})
        for (unsigned phase : {0u,1u})
            for (unsigned step = 0; step < 4u*extent; ++step)
            {
                const float grid = LightingCoordinate(float(step)*0.25f,extent,phase);
                const unsigned cells = (extent+1u)/2u;
                CHECK(grid >= 0.f && unsigned(grid+0.5f) < cells);
                const unsigned base = unsigned(grid);
                const float f = grid - float(base);
                CHECK(base < cells);
                if (f > 0.f) CHECK(base+1u < cells);
                if (base+1u == cells) CHECK(f == 0.f);
            }
}

TEST(lighting_history_visits_the_nearest_tap_first_without_changing_the_bilinear_footprint)
{
    using DxrReflections::LightingCoordinate;
    using DxrReflections::LightingHistoryOffset;
    for (unsigned extent : {1u,2u,3u,4u,533u,800u,1281u,16384u})
        for (unsigned phase : {0u,1u})
            for (float position : {0.f,0.5f,1.f,1.5f,1.75f,2.25f,extent-1.25f,extent-0.25f})
                for (float fy : {0.f,0.25f,0.5f,0.75f})
                {
                    const float x = LightingCoordinate((std::max)(0.f,position),extent,phase);
                    const int base = int(x);
                    const int nearest = int(x+0.5f), row = int(fy+0.5f);
                    const float dx = x - nearest, dy = fy - row;
                    const float fx = x - base;
                    unsigned visited = 0;
                    float total = 0.f;
                    for (int i = 0; i < 4; ++i)
                    {
                        const int u = nearest + LightingHistoryOffset(i & 1,dx) - base;
                        const int v = row + LightingHistoryOffset(i & 2,dy);
                        const int index = u + 2*v;
                        CHECK(index == (i ^ ((nearest-base) | (row << 1))));
                        const float weight = ((i & 1) ? std::abs(dx) : 1.f-std::abs(dx)) *
                                             ((i & 2) ? std::abs(dy) : 1.f-std::abs(dy));
                        CHECK(weight == (u ? fx : 1.f-fx) * (v ? fy : 1.f-fy));
                        visited |= 1u << index;
                        CHECK(base+u >= 0);
                        if ((base+u)*2 >= int(extent)) CHECK(weight == 0.f);
                        else total += weight;
                    }
                    CHECK(visited == 15u && total == 1.f);
                }
}

TEST(nrd_camera_keeps_unjittered_world_projection_and_half_resolution_sample_centres)
{
    RS::FrameData frame{};
    RS::ViewSequence camera;
    RS::NrdCamera nrd;
    CHECK(!nrd.Read(frame,1280,800));
    CHECK(camera.Perspective(frame,65,1.6f,0.12f,800,15,-8,3,28,-14));
    CHECK(!nrd.Read(frame,0,800));
    for (unsigned w : {1280u,853u})
    {
        const unsigned h = w == 1280 ? 800 : 533;
        for (frame.FrameIndex = 0; frame.FrameIndex < 4; ++frame.FrameIndex)
        {
            const float jitter[2] = {0.375f,-0.25f};
            RayTracingSceneProtocol::SetRasterOffsets(frame,jitter,jitter);
            CHECK(nrd.Read(frame,w,h));
            for (int axis = 0; axis < 2; ++axis)
            {
                const float extent = float(axis ? h : w);
                const float grid = std::ceil(extent * 0.5f);
                const float phase = float((frame.FrameIndex >> axis) & 1);
                const float uv = (100.f + phase + 0.5f - frame.Jitter[axis]) / extent;
                CHECK(std::abs(nrd.jitter[axis]) <= 0.5f);
                CHECK(std::abs((uv*nrd.uvScale[axis]+nrd.uvBias[axis])*grid -
                    (50.5f+nrd.jitter[axis])) < 0.0001f);
            }
            // Recompose P*V in column-major order and compare to the
            // producer's rows, including the padded last row and column.
            for (int row = 0; row < 4; ++row)
            for (int col = 0; col < 4; ++col)
            {
                float value = 0;
                for (int k = 0; k < 4; ++k)
                    value += nrd.projection[4*k+row] * nrd.view[4*col+k];
                float expected = frame.WorldToClip[row][col];
                if (row < 2)
                    expected = expected * nrd.uvScale[row] + (row ? -1.f : 1.f) *
                        (nrd.uvScale[row]-1.f+2.f*nrd.uvBias[row]) * frame.WorldToClip[3][col];
                CHECK(std::abs(value - expected) < 0.0001f);
            }
        }
    }
}

TEST(nrd_checkerboard_packs_one_active_diffuse_cell_per_horizontal_pair_and_compacts_skipped_lanes)
{
    using namespace DxrReflections;
    CHECK(CheckerboardDiffuseTag < (1u << GiCountShift));
    CHECK(!InactiveDiffuseHit(CheckerboardDiffuseTag));
    CHECK(DiffuseShadeBin(CheckerboardDiffuseTag) == 0u);
    CHECK(!StoresGiReservoirs(RasterGiHitsOnly));
    for (unsigned frame = 0; frame < 4; ++frame)
        for (unsigned y = 0; y < 4; ++y)
            for (unsigned pair = 0; pair < 5; ++pair)
            {
                const unsigned left = pair * 2u;
                const unsigned right = left + 1u;
                const bool leftActive = NrdDiffuseActiveCell(left,y,frame);
                const bool rightActive = NrdDiffuseActiveCell(right,y,frame);
                CHECK(leftActive != rightActive);
                CHECK(NrdDiffuseActiveCell(left,y,frame) != NrdDiffuseActiveCell(left,y,frame + 1u));
                CHECK(NrdIncidentX(left,true) == pair);
                CHECK(NrdIncidentX(right,true) == pair);
                CHECK(NrdIncidentX(left,false) == left);
                CHECK(NrdIncidentX(right,false) == right);
            }
    // Even frame matches NRD CheckerboardMode::BLACK (B W / W B).
    CHECK(NrdDiffuseActiveCell(0,0,0));
    CHECK(!NrdDiffuseActiveCell(1,0,0));
    CHECK(!NrdDiffuseActiveCell(0,1,0));
    CHECK(NrdDiffuseActiveCell(1,1,0));
    // Matte surfaces keep full shadow headroom; glossy/grazing mirrors protect reflections.
    CHECK(ReflectionShadowFloorWeight(0.0f,1.0f,0.0f) == 0.0f);
    CHECK(ReflectionShadowFloorWeight(1.0f,0.8f,1.0f) > 0.8f);
    CHECK(ReflectionShadowFloorWeight(0.8f,0.1f,0.0f) > ReflectionShadowFloorWeight(0.8f,0.1f,1.0f));
}

TEST(upscale_lighting_reprojects_depth_and_pixels_across_camera_and_clip_changes)
{
    using namespace UpscaleInput;
    RS::FrameData frame{};
    RS::ViewSequence camera;
    constexpr unsigned width = 853, height = 533;
    constexpr float aspect = float(width)/height;
    CHECK(camera.Perspective(frame,90,aspect,0.1f,500,0,0,0,0,0));
    frame.Flags |= RS::ReflectionFlags::HistoryValid;
    CHECK(camera.Perspective(frame,90,aspect,0.05f,800,1,2,-1,0,0));
    const auto projection = RS::LightingDepthProjection::From(frame,width,height);
    CHECK(RS::LightingDepthProjection::From(frame,0,height).inverseRange == 0.f);
    CHECK(std::abs(projection.inverseFar - 1.f/800.f) < 1e-8f);
    CHECK(std::abs(projection.inverseRange - (20.f-1.f/800.f)) < 1e-5f);
    for (float distance : {5.f,20.f,400.f})
    {
        // The camera advanced two metres, one right and one down. At a
        // 90 degree vertical FOV one metre spans height/(2*distance) pixels.
        const float q = (1.f/distance - projection.inverseFar) / projection.inverseRange;
        const float before = distance + 2.f;
        for (float x : {0.25f,426.75f,852.5f})
            for (float y : {0.5f,266.f,532.75f})
            {
                const auto project = [&](int row)
                {
                    const auto& r = projection.previous[row];
                    return r[0]*x + r[1]*y + r[2]*q + r[3];
                };
                // Zero reciprocal depth cancels all three components
                // of translation while following the previous rotation.
                const auto ray = [&](int row)
                {
                    const auto& r = projection.previous[row];
                    return r[0]*x + r[1]*y - r[2]*(projection.inverseFar/projection.inverseRange) + r[3];
                };
                CHECK(std::abs(ray(0)/ray(2)-x) < 0.001f);
                CHECK(std::abs(ray(1)/ray(2)-y) < 0.001f);
                const float ratio = project(2);
                CHECK(std::abs(ratio - before/distance) < 1e-5f);
                CHECK(std::abs(project(0)/ratio - (x*distance + width + 0.5f*height)/before) < 0.001f);
                CHECK(std::abs(project(1)/ratio - (y*distance + height + 0.5f*height)/before) < 0.001f);
                const float limit = InputDepthTolerance(1.f-q)*projection.inverseRange;
                CHECK(LightingDepthError(1.f/distance,1.f/before,ratio,0.f,0.f,limit) < limit);
                CHECK(LightingDepthError(1.f/distance,0.5f/before,ratio,0.f,0.f,limit) > 2.f*limit);
            }
    }
}

TEST(shadow_projection_reuses_the_rotation_ray_for_inverse_depth)
{
    using Projection = RS::LightingDepthProjection;
    RS::FrameData frame{};
    RS::ViewSequence camera;
    constexpr unsigned width = 853, height = 533;
    constexpr float aspect = float(width)/height;
    CHECK(camera.Perspective(frame,72,aspect,0.2f,500,0,0,0,9,-4));
    frame.Flags |= RS::ReflectionFlags::HistoryValid;
    CHECK(camera.Perspective(frame,84,aspect,0.05f,800,1,2,-1,-3,6));
    // Include a projection whose inverse has a nonzero spatial Z column.
    for (float skew : {0.f,0.05f})
    {
        frame.ClipToRelativeWorld[0][2] = skew;
        const auto raster = Projection::From(frame,width,height);
        const auto inverse = Projection::From(frame,width,height,Projection::DepthAxis::InverseViewDepth);
        for (float invZ : {0.f,1.f/800.f,1.f/32.f,0.2f,1.f})
            for (float x : {0.25f,426.75f,852.5f})
                for (float y : {0.5f,266.f,532.75f})
                    for (int row = 0; row < 3; ++row)
                    {
                        const auto& a = raster.previous[row];
                        const auto& b = inverse.previous[row];
                        const float q = (invZ-raster.inverseFar)/raster.inverseRange;
                        const float expected = a[0]*x + a[1]*y + a[2]*q + a[3];
                        const float ray = b[0]*x + b[1]*y + b[3];
                        const float actual = ray + b[2]*invZ;
                        CHECK(std::abs(expected-actual) < (row == 2 ? 1e-5f : 0.001f));
                    }
    }
}

TEST(upscale_lighting_separates_reserved_depth_from_sky_and_surfaces)
{
    using namespace UpscaleInput;
    constexpr float limit = 0.01f;
    const float sky = LightingInverseDepth(1.f,7.5f,0.5f);
    CHECK(sky == 0.f);
    CHECK(LightingInverseDepth(0.5f,7.5f,0.5f) == 4.25f);
    CHECK(LightingInverseDepth(0.999999f,7.5f,0.5f) > 0.5f);
    for (float z : {-1.f,0.f,1.01f,std::numeric_limits<float>::infinity(),std::numeric_limits<float>::quiet_NaN()})
    {
        const float invalid = LightingInverseDepth(z,7.5f,0.5f);
        CHECK(invalid < 0.f);
        for (float other : {invalid,sky,8.f})
        {
            CHECK(LightingDepthError(invalid,other,1.f,0.f,0.f,limit) >= 2.f*limit);
            CHECK(LightingDepthError(other,invalid,1.f,0.f,0.f,limit) >= 2.f*limit);
        }
    }
}

TEST(upscale_lighting_distinguishes_object_motion_sky_and_invalid_projection)
{
    using UpscaleInput::LightingDepthError;
    constexpr float limit = 0.01f;
    CHECK(LightingDepthError(0.25f,0.25f,1.5f,1.5f,0.f,limit) == 0.f);
    CHECK(LightingDepthError(0.25f,0.25f,1.5f,0.f,1.f,limit) > 2.f*limit);
    CHECK(LightingDepthError(0.f,0.f,1.f,0.f,0.f,limit) == 0.f);
    CHECK(LightingDepthError(0.f,0.f,-1.f,0.f,0.f,limit) >= 2.f*limit);
    CHECK(LightingDepthError(0.f,0.001f,1.f,0.f,0.f,limit) >= 2.f*limit);
    CHECK(LightingDepthError(0.001f,0.f,1.f,0.f,0.f,limit) >= 2.f*limit);
    CHECK(LightingDepthError(0.25f,0.25f,-1.f,4.f,0.f,limit) >= 2.f*limit);
}

TEST(shadow_interpolation_requires_complete_motion_and_camera_translation)
{
    RS::FrameData frame{};
    frame.Flags = RS::ReflectionFlags::SunShadows;
    frame.SunIntensity = 1.f;
    CHECK(!RS::CanTrackSunShadow(frame,false));
    auto& m = frame.RelativeWorldToPreviousClip;
    m[2][3] = 0.1f; // clip Z alone does not displace a receiver
    CHECK(!RS::CanTrackSunShadow(frame,false));
    m[3][3] = -0.5f;
    CHECK(RS::CanTrackSunShadow(frame,false));
    CHECK(!RS::CanTrackSunShadow(frame,true));
    m[0][3] = std::numeric_limits<float>::infinity();
    CHECK(!RS::CanTrackSunShadow(frame,false));
    m[0][3] = 0.f;
    frame.SunIntensity = 0.f;
    CHECK(!RS::CanTrackSunShadow(frame,false));
    frame.SunIntensity = 1.f;
    frame.Flags = 0;
    CHECK(!RS::CanTrackSunShadow(frame,false));
}

TEST(chassis_origin_adds_the_root_offset_to_both_world_layouts)
{
    float world[16]{}, root[12]{}, p[3]{};
    world[12] = 100.f;
    world[13] = -50.f;
    root[3] = 0.5f;
    root[7] = -1.f;
    root[11] = 2.f;
    GtaIV::ChassisOrigin(world,root,p);
    CHECK(p[0] == 100.5f && p[1] == -51.f && p[2] == 2.f);
    world[12] = world[13] = 0.f;
    world[3] = -500.f;
    world[11] = 4.f;
    GtaIV::ChassisOrigin(world,root,p);
    CHECK(p[0] == -499.5f && p[1] == -1.f && p[2] == 6.f);
    GtaIV::ChassisOrigin(world,nullptr,p);
    CHECK(p[0] == -500.f && p[1] == 0.f && p[2] == 4.f);
    CHECK(GtaIV::RimShader(2728) && GtaIV::RimShader(2740) && !GtaIV::RimShader(2735));
}

TEST(raster_shadow_tracks_body_displacement_independently_of_the_camera)
{
    double view[4][4]{};
    view[0][0] = view[1][1] = view[2][3] = 1.;
    double previous[4][4]{};
    previous[0][0] = previous[1][1] = previous[2][3] = 1.;
    previous[3][0] = 0.5;
    float centre[3]{0.f,0.f,10.f}, old[3]{-0.25f,0.f,10.f};
    const auto project = [&] { return RS::ProjectCaster(previous,view,previous,centre,old,1280,800,400.,7.5f); };
    const auto caster = project();
    CHECK(caster.hint.Active());
    CHECK(caster.hint.centre[0] == 640.f && caster.hint.centre[1] == 400.f && caster.hint.centre[2] == 10.f);
    const auto& m = caster.previous;
    const float roadX = m[0][0]*640.f + m[0][1]*400.f + m[0][2]/10.f + m[0][3];
    CHECK(roadX == 672.f);
    CHECK(roadX + caster.hint.displacement[0]/10.f == 656.f);
    old[0] = -0.5f;
    CHECK(roadX + project().hint.displacement[0]/10.f == 640.f);
    old[0] = 0.f;
    CHECK(!project().hint.Active());
    old[0] = -15.f;
    CHECK(!project().hint.Active());
    old[0] = 0.25f;
    centre[2] = old[2] = -10.f;
    CHECK(!project().hint.Active());
}

TEST(motion_repair_history_does_not_cross_a_reset_or_masquerade_as_a_caster)
{
    RS::DX12::InputHistory grid{42,1280,720,0,0,true,false,false,true,true};
    const auto previous = grid.Previous(43,false);
    CHECK(previous.flow && !previous.ReuseCaster(true,true));
    CHECK(!grid.Previous(43,true).flow);
    CHECK(!grid.Previous(44,false).flow);
    CHECK(!(UpscaleInput::ProfileCaster & UpscaleInput::InputColorMask));
}

TEST(caster_history_resets_on_cuts_gaps_and_lighting_source_changes)
{
    RS::DX12::InputHistory h{14,1280,800,0,0,true,false,true,false};
    CHECK(h.Previous(15,false).ReuseCaster(false,false));
    CHECK(!h.Previous(15,true).ReuseCaster(false,false));
    CHECK(!h.Previous(16,false).ReuseCaster(false,false));
    CHECK(!h.ReuseCaster(true,true));
    h.litScene = true;
    CHECK(h.ReuseCaster(true,true));
    CHECK(!h.ReuseCaster(true,false));
    CHECK(!h.ReuseCaster(false,true));
}

TEST(caster_field_preserves_finite_half_values_and_rejects_stationary_edges)
{
    using namespace UpscaleInput;
    for (float delta : {-1.f,-0.05f,0.f,0.2f,1.f,2.f,4.f})
        for (float y : {0.f,0.25f,0.75f,1.f})
        {
            const unsigned bits = PackCasterLight(delta,y);
            CHECK(bits >= 0xc000u && bits < 0xfc00u);
            CHECK(std::abs(UnpackLightingDelta(bits)-delta) < (delta <= 1.f ? 0.011f : 0.066f));
            CHECK(std::abs(CasterBrightness(bits)-y) < 0.004f);
        }
    CHECK(CasterEdgeWeight(0.2f,0.7f,0.7f,0.2f) == 1.f);
    CHECK(CasterEdgeWeight(0.7f,0.2f,0.2f,0.7f) == 1.f);
    CHECK(CasterEdgeWeight(0.2f,0.7f,0.2f,0.7f) == 0.f);
    CHECK(CasterEdgeWeight(0.2f,0.2f,0.7f,0.2f) == 0.f);
    CHECK(CasterEdgeWeight(0.2f,0.7f,0.7f,0.6f) == 0.f);
}

TEST(caster_sweep_corrects_both_sides_of_the_same_edge_in_either_direction)
{
    using namespace UpscaleInput;
    // In a chase camera the shadow edge remains at pixel 100. The
    // road moves under it. A one-sided test corrects half the interval.
    const float projection[3][4]{{1.f,0.f},{0.f,1.f},{}};
    for (int travel : {-24,-4,4,24})
    for (bool entering : {false,true})
    {
        const auto light = [entering](int px) { return (px < 100) == entering ? 0.2f : 0.7f; };
        const int distance = std::abs(travel);
        int forward = 0, reverse = 0;
        for (int p = 100-2*distance; p < 100+2*distance; ++p)
        {
            const int old = p+travel;
            const bool back = CasterReverseSweep(true,light(p),light(old),light(p));
            const auto endpoint = ProjectShadowEndpoint(projection,float(back ? p : old),0.f,
                float(back ? -travel : travel),0.f,1.f,1.f);
            const int q = p+int(endpoint.dx);
            const float weight = back
                ? CasterReverseWeight(light(p),light(q),light(p),light(q+travel),light(q))
                : CasterEdgeWeight(light(p),light(q),light(old),light(p));
            const bool nearEdge = p >= 100-distance && p < 100+distance;
            CHECK(weight == (nearEdge ? 1.f : 0.f));
            if (weight > 0.f) ++(back ? reverse : forward);
        }
        CHECK(forward == distance && reverse == distance);
    }
}

TEST(caster_reverse_sweep_rejects_road_markings_and_mismatched_history)
{
    using namespace UpscaleInput;
    CHECK(CasterReverseSweep(false,0.2f,0.7f,0.2f));
    CHECK(CasterReverseWeight(0.2f,0.7f,0.2f,0.2f,0.7f) == 1.f);
    CHECK(CasterReverseWeight(0.2f,0.7f,0.2f,0.7f,0.7f) == 0.f);
    CHECK(CasterReverseWeight(0.2f,0.7f,0.7f,0.2f,0.7f) == 0.f);
    CHECK(CasterReverseWeight(0.2f,0.7f,0.2f,0.2f,0.2f) == 0.f);
    CHECK(CasterReverseWeight(0.2f,0.25f,0.2f,0.2f,0.25f) == 0.f);
}

TEST(shadow_motion_requires_two_sunlit_fields_and_continuous_dxr_history)
{
    namespace F = RS::ReflectionFlags;
    RS::FrameData frame{};
    frame.Flags = F::SunShadows | F::DiffuseGI | F::HistoryValid;
    frame.SunIntensity = 1.f;
    const auto stationary = RS::SunShadowInput::From(frame,frame.Flags,false);
    CHECK(stationary.present && !stationary.moving);
    frame.RelativeWorldToPreviousClip[0][3] = 0.25f;
    const auto enabled = RS::SunShadowInput::From(frame,frame.Flags,false);
    const auto missing = RS::SunShadowInput::From(frame,frame.Flags & ~F::SunShadows,false);
    CHECK(!missing.present && !missing.moving);
    CHECK(!enabled.CanReuse(missing.present));
    CHECK(enabled.CanReuse(stationary.present));
    const auto cut = RS::SunShadowInput::From(frame,frame.Flags & ~F::HistoryValid,false);
    CHECK(cut.present && cut.moving && !cut.CanReuse(true));
    CHECK(enabled.CanReuse(cut.present));
    CHECK(!RS::SunShadowInput::From(frame,frame.Flags,true).CanReuse(true));
    frame.Fx.Debug = 8;
    CHECK(!RS::SunShadowInput::From(frame,frame.Flags,false).present);
    frame.Fx.Debug = 0;
    frame.SunIntensity = 0.f;
    CHECK(!RS::SunShadowInput::From(frame,frame.Flags,false).present);
}

TEST(shadow_motion_resamples_continuous_lighting_when_the_render_grid_changes)
{
    namespace F = RS::ReflectionFlags;
    using RS::DX12::InputHistory;
    RS::FrameData frame{};
    frame.Flags = F::SunShadows | F::HistoryValid;
    frame.SunIntensity = 1.f;
    frame.RelativeWorldToPreviousClip[0][3] = 0.25f;
    const InputHistory previous{17,853,533,0.375f,0.25f,true,true};
    RS::ScreenSubmission submitted{};
    submitted.activeFlags = frame.Flags & ~F::HistoryValid;
    const auto shadow = [&](bool continuous, unsigned changed, bool partial) {
        const auto reuse = DxrReflections::PlanLightingHistory(frame.Flags,continuous,false,changed);
        submitted.rescaledHistory = reuse.Rescaled();
        return RS::SunShadowInput::From(frame,submitted.TemporalInputFlags(),partial);
    };
    const auto valid = shadow(true,0u,false);
    CHECK(valid.CanReuse(previous.Previous(18,false).sun));
    CHECK(!(submitted.activeFlags & F::HistoryValid));
    CHECK(!valid.CanReuse(previous.Previous(19,false).sun));
    CHECK(!valid.CanReuse(previous.Previous(18,true).sun));
    CHECK(!shadow(false,0u,false).CanReuse(true));
    CHECK(!shadow(true,F::SunShadows,false).CanReuse(true));
    CHECK(!shadow(true,0u,true).CanReuse(true));
    frame.Flags &= ~F::HistoryValid;
    CHECK(!shadow(true,0u,false).CanReuse(true));
}

TEST(shadow_match_rejection_keeps_every_edge_with_positive_weight)
{
    using namespace UpscaleInput;
    CHECK(!ShadowMatchPossible(-0.2f,0.f,0.f));
    CHECK(ShadowMatchPossible(-0.2f,0.f,-0.2f));
    for (float current : {-0.3f,-0.1f,0.f,0.2f})
        for (float prior : {-0.3f,-0.1f,0.f,0.2f})
            for (float tracked : {-0.3f,-0.1f,0.f,0.2f})
                for (float neighbour : {-1.f,-0.2f,0.f,1.f})
                    CHECK(ShadowMatchPossible(current,prior,tracked) ||
                        ShadowEdgeWeight(current,neighbour,prior,tracked) == 0.f);
}

TEST(interpolation_tracks_only_matching_moving_dark_edges)
{
    using UpscaleInput::ShadowEdgeWeight;
    // The leading and trailing edges have opposite contrast.
    CHECK(ShadowEdgeWeight(-0.2f,0.f,0.f,-0.2f) == 1.f);
    CHECK(ShadowEdgeWeight(0.f,-0.2f,-0.2f,0.f) == 1.f);
    const float partial = ShadowEdgeWeight(-0.2f,-0.1f,0.f,-0.21f);
    CHECK(partial > 0.f && partial < 0.8f);
    CHECK(ShadowEdgeWeight(-0.2f,0.f,-0.2f,-0.2f) == 0.f); // stationary
    CHECK(ShadowEdgeWeight(-0.2f,-0.2f,0.f,-0.2f) == 0.f); // interior
    CHECK(ShadowEdgeWeight(-0.2f,-0.4f,0.f,-0.2f) == 0.f); // wrong direction
    CHECK(ShadowEdgeWeight(-0.2f,0.f,0.f,0.f) == 0.f); // bad match
    CHECK(ShadowEdgeWeight(0.f,0.2f,0.2f,0.f) == 0.f); // highlight
}

TEST(shadow_edges_reject_a_nearby_tyre_and_follow_a_static_road_through_camera_motion)
{
    using UpscaleInput::StaticShadowReceiver;
    for (float w : {0.5f,1.f,2.f})
    {
        // The centre at x=100 projects to 108. A stationary tap at
        // x=140 projects to 150 under a 5% increase in magnification.
        CHECK(StaticShadowReceiver(108.f,50.f,108.f*w,50.f*w,w));
        CHECK(StaticShadowReceiver(150.f,50.f,150.f*w,50.f*w,w));
        CHECK(!StaticShadowReceiver(148.f,50.f,150.f*w,50.f*w,w));
        // A wheel travelling with the camera stays at x=103. The road
        // under it moved by just over eight pixels at the same depth.
        CHECK(!StaticShadowReceiver(103.f,50.f,111.15f*w,50.f*w,w));
        CHECK(StaticShadowReceiver(111.f,50.f,111.15f*w,50.f*w,w));
        CHECK(!StaticShadowReceiver(111.f,51.f,111.15f*w,50.f*w,w));
    }
    CHECK(!StaticShadowReceiver(108.f,50.f,-108.f,-50.f,-1.f));
}

TEST(fast_shadow_edges_can_cross_the_near_tap_in_either_direction)
{
    using namespace UpscaleInput;
    // At an eight-pixel displacement, a three-pixel tap can still
    // lie on the same side of the edge as the receiver.
    for (bool entering : {false,true})
    {
        const float current = entering ? -0.25f : 0.f;
        const float prior = entering ? 0.f : -0.25f;
        CHECK(ShadowMatchPossible(current,prior,current));
        CHECK(ShadowEdgeWeight(current,current,prior,current) == 0.f);
        CHECK(SearchShadowEndpoint(64.f,current,current,prior,current));
        CHECK(ShadowEdgeWeight(current,prior,prior,current) == 1.f);
        CHECK(!SearchShadowEndpoint(9.f,current,current,prior,current));
        CHECK(!SearchShadowEndpoint(64.f,current,prior,prior,current));
        CHECK(!SearchShadowEndpoint(64.f,current,current,prior,current+0.03f));
        // A darker neighbour approaches the target only on the trailing side.
        CHECK(SearchShadowEndpoint(64.f,current,current-0.1f,prior,current) == !entering);
    }
    CHECK(!SearchShadowEndpoint(64.f,-0.25f,-0.25f,0.2f,-0.25f));
    CHECK(!SearchShadowEndpoint(64.f,0.2f,0.2f,-0.25f,0.2f));
}

TEST(fast_shadow_tracking_follows_a_penumbra_but_rejects_reversed_edges)
{
    using namespace UpscaleInput;
    for (bool entering : {false,true})
    {
        const float current = entering ? -0.1f : 0.f;
        const float prior = entering ? 0.f : -0.1f;
        const float step = entering ? 0.025f : -0.025f;
        // The near sample differs too much to be flat but too little
        // to confirm the edge. The far endpoint matches the other side.
        CHECK(ShadowEdgeWeight(current,current+step,prior,current) == 0.f);
        CHECK(SearchShadowEndpoint(144.f,current,current+step,prior,current));
        CHECK(SearchShadowEndpoint(144.f,current,prior-step*0.5f,prior,current));
        CHECK(!SearchShadowEndpoint(144.f,current,current-step,prior,current));
        CHECK(!SearchShadowEndpoint(144.f,current,prior+step,prior,current));
        CHECK(!SearchShadowEndpoint(144.f,current,current+step,prior,current+step));
        CHECK(ShadowEdgeWeight(current,prior,prior,current,144.f) == 1.f);
        CHECK(ShadowEdgeWeight(current,current-step,prior,current,144.f) == 0.f);
        const float shortWeight = ShadowEdgeWeight(current,prior,prior,current);
        CHECK(shortWeight > 0.f && shortWeight < 0.6f);
        float last = shortWeight;
        for (int i = 0; i <= 24; ++i)
        {
            const float distance = 3.f + float(i)*0.125f;
            const float w = ShadowEdgeWeight(current,prior,prior,current,distance*distance);
            CHECK(w >= last && w <= 1.f);
            if (!i) CHECK(w == shortWeight);
            last = w;
        }
        CHECK(last == 1.f);
        CHECK(ShadowEdgeWeight(current,prior+step,prior,current,144.f) ==
            ShadowEdgeWeight(current,prior+step,prior,current));
    }
}

TEST(long_shadow_sweeps_require_matching_light_on_both_sides_and_fade_before_cutoff)
{
    using namespace UpscaleInput;
    for (bool entering : {false,true})
    {
        const float current = entering ? -0.2f : 0.f;
        const float prior = entering ? 0.f : -0.2f;
        CHECK(ShadowSweepWeight(64.f*64.f,current,current,prior,current) == 1.f);
        CHECK(ShadowSweepWeight(65.f*65.f,current,current,prior,current) == 0.f);
        CHECK(ShadowSweepWeight(80.f*80.f,current,prior,prior,current+0.02f) == 0.f);
        CHECK(ShadowSweepWeight(80.f*80.f,current,prior-0.02f,prior,current) == 0.f);
        float weight = 1.f;
        for (int i = 65; i <= 128; ++i)
        {
            const float next = ShadowSweepWeight(float(i*i),current,prior,prior,current);
            CHECK(i <= 96 ? next == 1.f : next < weight);
            weight = next;
        }
        CHECK(weight == 0.f);
    }
    CHECK(ShadowSweepWeight(6400.f,-0.2f,0.2f,0.2f,-0.2f) == 0.f);
}

TEST(shadow_endpoint_returns_to_the_current_road_under_zoom_roll_and_perspective)
{
    using UpscaleInput::ProjectShadowEndpoint;
    float m[3][4]{{1,0},{0,1},{0,0}};
    // Camera advance changes the road depth by more than the local 4% test.
    auto endpoint = ProjectShadowEndpoint(m,300,120,0,-12,1,1.125f);
    CHECK(endpoint.dx == 0.f && endpoint.dy == -12.f);
    CHECK(std::abs(endpoint.depthRatio - 1.f/1.125f) < 1e-6f);
    m[0][0] = m[1][1] = 1.25f;
    endpoint = ProjectShadowEndpoint(m,300,120,10,-15,1,1);
    CHECK(endpoint.dx == 8.f && endpoint.dy == -12.f && endpoint.depthRatio == 1.f);
    m[0][0] = m[1][1] = 0.8f;
    m[0][1] = -0.6f;
    m[1][0] = 0.6f;
    m[2][0] = 0.0005f;
    m[2][1] = -0.001f;
    const float rayW = 0.95f, cameraW = 1.05f;
    for (float dx : {-22.f,16.f})
        for (float dy : {-12.f,20.f})
        {
            const float w = rayW + m[2][0]*dx + m[2][1]*dy;
            const float oldX = (300.f*rayW + m[0][0]*dx + m[0][1]*dy)/w;
            const float oldY = (120.f*rayW + m[1][0]*dx + m[1][1]*dy)/w;
            endpoint = ProjectShadowEndpoint(m,oldX,oldY,oldX-300.f,oldY-120.f,rayW,cameraW);
            CHECK(std::abs(endpoint.dx-dx) < 0.0001f && std::abs(endpoint.dy-dy) < 0.0001f);
            CHECK(std::abs(endpoint.depthRatio-w/cameraW) < 1e-6f);
        }
    float zoom[3][4]{{0.5f},{0,0.5f},{}};
    CHECK(ProjectShadowEndpoint(zoom,100,100,32,0,1,1).depthRatio == 1.f);
    CHECK(ProjectShadowEndpoint(zoom,100,100,48,0,1,1).dx == 96.f);
    CHECK(ProjectShadowEndpoint(zoom,100,100,64,0,1,1).depthRatio == 0.f);
    CHECK(ProjectShadowEndpoint(zoom,100,100,10,0,1,-1).depthRatio == 0.f);
    zoom[0][0] = 0.f;
    CHECK(ProjectShadowEndpoint(zoom,100,100,10,0,1,1).depthRatio == 0.f);
}

TEST(hard_shadow_motion_requires_agreement_on_both_sides)
{
    using UpscaleInput::ShadowEdgeWeight;
    CHECK(ShadowEdgeWeight(-0.3f,-0.1f,0.f,-0.3f) == 0.8f); // different far side
    CHECK(ShadowEdgeWeight(-0.3f,0.f,0.f,-0.26f) == 0.8f); // different near side
    CHECK(ShadowEdgeWeight(-0.3f,0.1f,0.1f,-0.3f) == 0.8f); // bright contribution
    for (float edge : {0.14f,0.16f,0.18f})
    {
        const float weight = ShadowEdgeWeight(-edge,0.f,0.f,-edge);
        CHECK(weight > 0.8f && weight < 1.f);
        CHECK(weight == ShadowEdgeWeight(0.f,-edge,-edge,0.f));
    }
    float last = 1.f;
    for (int step = 0; step <= 40; ++step)
    {
        const float offset = float(step) * 0.001f;
        const float weight = ShadowEdgeWeight(-0.3f,-offset,0.f,-0.3f);
        CHECK(weight <= last && weight >= 0.8f);
        last = weight;
    }
    CHECK(last == 0.8f);
}

TEST(interpolation_keeps_road_depth_paired_with_road_motion_next_to_a_moving_tyre)
{
    using namespace UpscaleInput;
    constexpr float road = 0.99f, tyre = 0.94f;
    // At a sloped road edge the first asphalt pixel is the nearest
    // sample for a pixel two columns away from the tyre.
    const auto layers = AddForegroundDepth(AddForegroundDepth({road,road},tyre),tyre);
    CHECK(ForegroundSupported(layers,road));
    for (unsigned flags : {0u, OutputMasks, InputReflection | OutputMasks | InputTransparency})
    {
        CHECK(AllowMotionDilation(flags,false,true,true));
        CHECK(!AllowMotionDilation(flags | InputInterpolation,false,true,true));
        CHECK(!AllowMotionDilation(flags,false,false,true));
        CHECK(AllowMotionDilation(flags | InputInterpolation,false,false,false));
        CHECK(!AllowMotionDilation(flags | InputInterpolation,true,false,false));
        CHECK(!AllowMotionDilation(flags,true,true,true));
    }
}

TEST(interpolation_bypasses_only_an_empty_motion_refinement)
{
    using namespace UpscaleInput;
    for (unsigned flags : {InputInterpolation, InputInterpolation | InputTransparency})
    {
        CHECK(CanSkipInputDispatch(flags,false));
        CHECK(!CanSkipInputDispatch(flags,true));
        for (unsigned extra : {InputReflection, OutputMasks, InputLighting, OutputLighting, InputLightingHistory,
                               InputColorMask, InputFlowHistory, InputRepair, InputMotionDebug, OutputFlow})
            CHECK(!CanSkipInputDispatch(flags | extra,false));
    }
    CHECK(!CanSkipInputDispatch(0u,false));
    CHECK(!CanSkipInputDispatch(InputTransparency,false));
}

TEST(shadow_motion_defers_direct_inputs_and_preserves_prepared_vectors)
{
    using namespace UpscaleInput;
    const unsigned host = InputInterpolation | InputTransparency;
    for (bool shared : {false,true})
    {
        const auto fallback = shared ? ShadowPass::Shared : ShadowPass::None;
        CHECK(SelectShadowPass(CanSkipInputDispatch(host,false),shared,true) == ShadowPass::Dedicated);
        CHECK(SelectShadowPass(CanSkipInputDispatch(host,false),shared,false) == fallback);
        CHECK(SelectShadowPass(CanSkipInputDispatch(host,true),shared,true) == fallback);
        for (unsigned extra : {InputReflection, OutputMasks, InputReflection | OutputMasks})
            CHECK(SelectShadowPass(CanSkipInputDispatch(host | extra,false),shared,true) == fallback);
    }
}

TEST(shadow_history_seeding_preserves_the_original_motion_resource)
{
    using namespace UpscaleInput;
    const auto seed = LightingFeatures(true,false,true,false);
    const auto track = LightingFeatures(true,false,true,true);
    CHECK((seed & OutputLighting) != 0);
    CHECK(!WritesPreparedMotion(true,seed));
    CHECK(!WritesPreparedMotion(true,seed | InputTransparency));
    CHECK(WritesPreparedMotion(true,track));
    CHECK(WritesPreparedMotion(false,seed));
    CHECK(WritesPreparedMotion(false,0u));
}

TEST(upscale_highlights_follow_the_lit_scene_without_requiring_history)
{
    using namespace UpscaleInput;
    CHECK(LightingFeatures(false,true,true,true) == 0u);
    CHECK(LightingFeatures(true,false,false,false) == 0u);
    CHECK(LightingFeatures(true,true,false,false) == InputLighting);
    CHECK(LightingFeatures(true,true,false,true) == InputLighting);
    CHECK(LightingFeatures(true,false,true,false) == (InputLighting | OutputLighting));
    CHECK(LightingFeatures(true,true,true,true) == (InputLighting | OutputLighting | InputLightingHistory));
}

TEST(upscale_highlight_culling_preserves_the_full_reactive_mask)
{
    using namespace UpscaleInput;
    CHECK(InputHighlightWeight(false,1.f,0.f) == 0.f);
    CHECK(InputHighlightWeight(true,1.f,0.5f) == 0.f);
    CHECK(InputHighlightWeight(true,1.f,0.25f) == 0.5f);
    for (float alpha : {0.f,0.1f,0.5f,1.f})
        for (float coverage : {alpha,0.25f,0.5f,1.f})
            for (float reactive : {alpha,0.25f,0.75f,1.f})
                for (float peak : {0.f,0.5f,1.f})
                {
                    if (reactive < alpha || coverage < alpha) continue;
                    const float full = peak * std::max(alpha, coverage * 0.5f);
                    const float culled = peak * InputHighlightWeight(true, coverage, reactive);
                    CHECK(std::max(reactive,full) == std::max(reactive,culled));
                }
}

TEST(upscale_reflection_motion_recovers_the_traced_finish)
{
    using namespace RasterHistory;
    CHECK(ReflectionMotionConfidence(0.f) == 1.f);
    CHECK(ReflectionMotionConfidence(0.25f) == 0.f);
    CHECK(ReflectionMotionConfidence(0.5f) == 0.f);
    CHECK(ReflectionMotionGloss(0.4f,0.f) == 0.4f);
    CHECK(ReflectionMotionGloss(1.f,ReflectionMotionConfidence(0.04f)) == 1.f);
    for (unsigned byte = 10; byte < 64; ++byte)
    {
        const float rough = byte / 255.f;
        const float confidence = ReflectionMotionConfidence(rough);
        CHECK(confidence > 0.f);
        CHECK(std::abs(ReflectionMotionGloss(0.44f,confidence) - (1.f - rough)) < 1e-6f);
    }
}

TEST(upscale_mask_limits_preserve_reactivity_and_composition_independently)
{
    using namespace UpscaleInput;
    CHECK(ForegroundMaskLimit(true) == 0.18f);
    CHECK(ForegroundMaskLimit(false) == 0.45f);
    CHECK(LightingMaskLimit == 0.75f);
    CHECK(ReflectionCanRaiseMasks(0.5f, 1.f, 0.24f, false));
    CHECK(ReflectionCanRaiseMasks(0.5f, 0.49f, 1.f, true));
    CHECK(!ReflectionCanRaiseMasks(0.5f, 0.49f, 1.f, false));
    CHECK(!ReflectionCanRaiseMasks(0.5f, 0.5f, 0.25f, true));
    for (float reactive : {0.f,0.18f,0.45f,0.75f,1.f})
        for (float coverage : {0.f,0.125f,0.25f,0.5f,1.f})
            for (float confidence : {0.f,0.25f,0.5f,0.75f,1.f})
                for (float gloss : {0.f,0.3f,1.f})
                    for (float disagreement : {0.f,0.7f,1.f})
                    {
                        const float weight = confidence * gloss;
                        const bool fetch = ReflectionCanRaiseMasks(1.f, reactive, coverage, true);
                        const bool respond = ReflectionCanRaiseMasks(confidence, reactive, coverage, disagreement > 0.f);
                        const float culled = fetch && respond ? weight : 0.f;
                        CHECK(std::max(reactive,weight*disagreement) == std::max(reactive,culled*disagreement));
                        CHECK(std::max(coverage,weight*0.5f) == std::max(coverage,culled*0.5f));
                    }
}

TEST(taa_and_upscale_motion_dilation_require_support_at_the_nearest_depth)
{
    using namespace RasterHistory;
    using UpscaleInput::ReflectionMotionCandidate;
    constexpr float z = 0.99f;
    const auto gather = [](float receiver, const std::array<float,4>& taps)
    {
        ForegroundDepths depths{receiver,receiver};
        for (float tap : taps)
            depths = AddForegroundDepth(depths,InputDonorDepth(tap,receiver));
        return depths;
    };
    const auto single = gather(z,{0.f,0.f,0.94f,1.f});
    CHECK(single.closest < z && !ForegroundSupported(single,z));
    CHECK(!ReflectionMotionCandidate(InputForeground(single.closest,z,InputDepthTolerance(z)),false,true));
    // The pair of farther pixels cannot confirm the nearest isolated one.
    std::array<float,4> crossing{0.f,0.8f,0.94f,0.941f};
    do
    {
        const auto depths = gather(z,crossing);
        CHECK(depths.closest == 0.8f && depths.second == 0.94f);
        CHECK(!ForegroundSupported(depths,z));
    } while (std::next_permutation(crossing.begin(),crossing.end()));
    CHECK(ForegroundSupported(gather(z,{0.94f,0.941f,0.f,1.f}),z));
    CHECK(ForegroundSupported(gather(1.f,{0.f,0.f,0.999f,0.999f}),1.f));
}

TEST(standard_depth_can_test_foreground_after_selecting_the_nearest_two_samples)
{
    using namespace RasterHistory;
    for (float z : {0.01f,0.5f,0.95f,0.99999f,1.f})
    {
        const float edge = InputDepthTolerance(z);
        const float taps[] = {0.f, z - 2*edge, z - 1.5f*edge, z - edge, z - 0.5f*edge, z, 1.f};
        for (float a : taps) for (float b : taps) for (float c : taps)
        {
            ForegroundDepths accepted{z,z}, allDepths{z,z};
            for (float d : {a,b,c})
            {
                if (InputForeground(d,z,edge)) accepted = AddForegroundDepth(accepted,d);
                allDepths = AddForegroundDepth(allDepths,InputDonorDepth(d,z));
            }
            CHECK(InputForeground(allDepths.closest,z,edge) == (accepted.closest < z));
            const bool supported = accepted.second < z &&
                accepted.second - accepted.closest <= InputDepthTolerance(accepted.closest);
            CHECK(ForegroundSupported(allDepths,z) == supported);
            if (supported) CHECK(allDepths.closest == accepted.closest);
        }
    }
}

TEST(history_neighbours_use_only_the_boundary_they_can_cross)
{
    for (int size : {1,2,3,7,533,853,1280,1920,4096})
    {
        const float texel = 1.f / float(size);
        for (int p = 0; p < size; ++p)
            for (int offset = -1; offset <= 1; ++offset)
            {
                const float centre = (float(p) + 0.5f) * texel;
                CHECK(RasterHistory::HistoryNeighbourAxis(centre,texel,offset) ==
                      (p + offset >= 0 && p + offset < size));
            }
    }
}

TEST(taa_border_clamping_cannot_confirm_a_single_foreground_tap)
{
    using namespace RasterHistory;
    // At the left border both samples return the same clamped texel.
    // Only the second position belongs to the active raster.
    constexpr float z = 0.99f;
    ForegroundDepths layers{z,z};
    for (float x : {-0.5f,0.5f})
        if (InsideRaster(x,0.5f,8,8) && InputForeground(0.94f,z,InputDepthTolerance(z)))
            layers = AddForegroundDepth(layers,0.94f);
    CHECK(layers.closest == 0.94f && !ForegroundSupported(layers,z));
    CHECK(ForegroundSupported(AddForegroundDepth(layers,0.94f),z));
    CHECK(!SteadyForegroundSupported(layers,z,0.002f));
    CHECK(SteadyForegroundSupported(AddForegroundDepth(layers,0.94f),z,0.002f));
}

TEST(steady_depth_keeps_the_clamp_but_requires_two_matching_log_depth_donors)
{
    using namespace RasterHistory;
    constexpr float z = 0.75f, edge = 1.f / 512.f;
    const auto single = AddForegroundDepth({z,z},z - 4*edge);
    CHECK(single.closest == z - 4*edge);
    CHECK(!SteadyForegroundSupported(AddForegroundDepth(single,z + edge),z,edge));
    CHECK(!SteadyForegroundSupported(AddForegroundDepth(single,z - 2*edge),z,edge));
    CHECK(SteadyForegroundSupported(AddForegroundDepth(single,z - 3*edge),z,edge));
    // The pair is close enough, but only one tap cleared the receiver.
    CHECK(!SteadyForegroundSupported({z - 2*edge,z - edge},z,edge));
}

TEST(upscale_thin_foreground_counts_only_visible_neighbours)
{
    using UpscaleInput::ThinForeground;
    for (unsigned w : {1u,2u,3u,9u})
        for (unsigned h : {1u,2u,3u,7u})
            for (unsigned y = 0; y < h; ++y)
                for (unsigned x = 0; x < w; ++x)
                {
                    unsigned neighbours = 0;
                    for (int dy = -1; dy <= 1; ++dy)
                        for (int dx = -1; dx <= 1; ++dx)
                            if ((dx || dy) && unsigned(int(x)+dx) < w && unsigned(int(y)+dy) < h)
                                ++neighbours;
                    for (unsigned farCount = 0; farCount <= neighbours; ++farCount)
                    {
                        const bool thin = ThinForeground(farCount,x,y,w,h);
                        CHECK(thin == (farCount > neighbours/2u));
                        float votes = 0.f;
                        for (unsigned i = 0; i < 8; ++i)
                        {
                            // Clamped taps outside the image can repeat a far texel.
                            const float d = i < farCount || i >= neighbours ? 1.f : 0.95f;
                            votes += RasterHistory::HistoryDepthVote(i < neighbours,d,0.95f);
                        }
                        CHECK((votes > 0.f) == thin);
                    }
                }
}

TEST(lighting_history_scales_motion_before_applying_previous_jitter)
{
    using namespace UpscaleInput;
    CHECK(LightingHistoryPixel(127.5f, 1.f, -0.25f) == 127.25f);
    CHECK(LightingHistoryPixel(127.5f, 0.5f, 0.375f) == 64.125f);
    CHECK(LightingHistoryPixel(127.5f, 2.f, -0.375f) == 254.625f);
    // The previous active rectangle can be smaller than the allocation.
    const float x = LightingHistoryPixel(1279.5f, 853.f / 1280.f, 0.375f);
    const float y = LightingHistoryPixel(799.5f, 533.f / 800.f, -0.375f);
    CHECK(InsideRaster(x, y, 1280u, 800u));
    CHECK(!InsideRaster(x, y, 853u, 533u));
    CHECK(InsideRaster(x - 1.f, y, 853u, 533u));
}

TEST(reflection_history_rejects_partial_footprints_outside_the_active_image)
{
    using RasterHistory::InsideRaster;
    // The sample centre is outside, but a bilinear gather still sees
    // 25% of the last row or column on an odd-sized target.
    CHECK(!InsideRaster(853.25f, 20.5f, 853u, 533u));
    CHECK(!InsideRaster(99.5f, 533.25f, 853u, 533u));
    CHECK(!InsideRaster(-0.25f, 0.5f, 1u, 1u));
    CHECK(InsideRaster(0.25f, 0.5f, 1u, 1u));
    CHECK(!InsideRaster(1.f, 0.5f, 1u, 1u));
    CHECK(!InsideRaster(0.5f, 1.f, 1u, 1u));
    // Jitter belongs to the history lookup, never to normalized motion.
    CHECK(InsideRaster(852.75f - 0.375f, 0.5f, 853u, 533u));
    CHECK(!InsideRaster(852.75f + 0.375f, 0.5f, 853u, 533u));
}

TEST(dxr_motion_ignores_jitter_when_selecting_rays_and_weighting_history)
{
    using RasterHistory::MotionFromRaster;
    // Both the native pixel centre convention and the D3D9 adapter.
    for (float origin : {0.f, 0.5f})
        for (float current : {-0.4375f, 0.f, 0.4375f})
            for (float previous : {-0.4375f, 0.f, 0.4375f})
                for (float motion : {-8.f, -3.f, -1.25f, 0.f, 1.25f, 3.f, 8.f})
                {
                    const float now = 320.5f;
                    const float lookup = now - (origin + current) + motion + (origin + previous);
                    CHECK(MotionFromRaster(lookup - now, origin + current, origin + previous) == motion);
                }
    // A diagonal lattice shift can cross the one-pixel temporal threshold
    // on a stationary image, or mask a genuine two-pixel pan on one axis.
    const float shift = 0.875f;
    CHECK(2.f * shift * shift > 1.f);
    CHECK(MotionFromRaster(shift, 0.0625f, 0.9375f) == 0.f);
    CHECK(MotionFromRaster(2.f - shift, 0.9375f, 0.0625f) == 2.f);
}

TEST(multiplicative_draws_cannot_be_reflected_as_smoke)
{
    using RS::ReflectionSprites::CanReflectBillboard;
    namespace B = RS::BillboardFlags;
    CHECK(CanReflectBillboard(B::Lit | B::SoftDepth));
    CHECK(CanReflectBillboard(B::Premultiplied | B::RequireTexture));
    for (auto unsupported : {B::Multiply,B::Triangle,B::MeshFace,B::MeshInstance})
        CHECK(!CanReflectBillboard(B::SoftDepth | B::RequireTexture | unsupported));
}

TEST(reflected_smoke_resolves_the_original_resident_billboard_after_sorting)
{
    using DxrReflections::SpriteTexture;
    RS::Billboard draws[2]{};
    auto& b = draws[1];
    b.TextureSlot = 17;
    b.Opacity = -0.5f;
    b.UvMin[0] = 0.25f;
    b.UvMax[0] = 0.5f;
    b.UvMax[1] = 1.f;
    auto resolve = [&](float index)
    {
        return SpriteTexture::Resolve(index,draws,2,[](uint32_t slot) { return slot == 17; });
    };
    const auto mapped = resolve(2.f);
    CHECK(mapped.slot == 17);
    b.Flags = RS::BillboardFlags::Multiply | RS::BillboardFlags::RequireTexture;
    CHECK(resolve(2.f).slot == 0);
    b.Flags = 0;
    CHECK(mapped.uvMin == RS::PackUnitUV(0.25f,0.f));
    CHECK(mapped.uvMax == RS::PackUnitUV(0.5f,1.f));
    CHECK(mapped.rotation == RS::PackHalf2(1.f,0.f));
    CHECK(resolve(0.f).slot == 0 && resolve(1.f).slot == 0);
    CHECK(resolve(1.5f).slot == 0 && resolve(3.f).slot == 0);
    CHECK(resolve(std::numeric_limits<float>::quiet_NaN()).slot == 0);
    b.Rotation = 0.7f;
    const auto rotated = resolve(2.f);
    CHECK(rotated.slot == 17 && rotated.rotation != mapped.rotation);
    b.TextureSlot = 18;
    const auto ellipse = resolve(2.f);
    CHECK(!ellipse.slot && !ellipse.uvMin && !ellipse.uvMax);
    CHECK(ellipse.rotation == rotated.rotation);
    b.TextureSlot = 17;
    b.Opacity = 1.f;
    CHECK(resolve(2.f).slot == 0);
    b.Opacity = -0.5f;
    b.UvMin[0] = 0.75f;
    b.UvMax[0] = 0.7502f;
    const auto narrow = resolve(2.f);
    CHECK(narrow.slot == 17 && (narrow.uvMin & 65535u) < (narrow.uvMax & 65535u));
    b.UvMax[0] = 0.750001f;
    CHECK(resolve(2.f).slot == 0);
    b.UvMin[0] = b.UvMax[0];
    CHECK(resolve(2.f).slot == 0 && resolve(2.f).rotation == rotated.rotation);
    b.Rotation = std::numeric_limits<float>::quiet_NaN();
    CHECK(resolve(2.f).rotation == 0);
}

TEST(reflected_world_recognizes_static_masonry_and_pavement_without_vertex_visibility)
{
    using DxrScene::WorldReflectionSurface;
    namespace F = RS::InstanceFlags;
    CHECK(WorldReflectionSurface(DxrScene::MetaVertexVisibility,false,false,false));
    for (unsigned family : {F::Masonry,F::Pavement})
    {
        CHECK(WorldReflectionSurface(family,true,false,false));
        CHECK(!WorldReflectionSurface(family,false,false,false));
        CHECK(!WorldReflectionSurface(family,true,true,false));
        CHECK(!WorldReflectionSurface(family,true,false,true));
    }
    CHECK(!WorldReflectionSurface(F::Clearcoat,true,false,false));
    CHECK(!WorldReflectionSurface(0u,true,false,false));
}

TEST(reflected_screen_layer_matches_radial_distance_before_perspective_division)
{
    using DxrReflections::ScreenLayerMatches;
    for (float centre : {0.02f,0.5f,6.f,20.f,100.f})
    {
        const float radius = (std::max)(0.03f,0.005f * centre);
        const float lo = (std::max)(0.f,centre - radius), hi = centre + radius;
        for (float factor : {-1.01f,-0.99f,0.f,0.99f,1.01f})
            for (float w : {-0.25f,0.001f,0.1f,1.f,16.f})
            {
                const float distance = (std::max)(0.f,centre + factor * radius);
                const float x = 0.6f * distance * w, z = 0.8f * distance * w;
                CHECK(ScreenLayerMatches(x*x + z*z,w,lo*lo,hi*hi) ==
                    (std::abs(std::sqrt(x*x + z*z) / std::abs(w) - centre) <= radius));
            }
    }
    CHECK(ScreenLayerMatches(4.f,2.f,1.f,4.f));
    CHECK(ScreenLayerMatches(16.f,2.f,1.f,4.f));
    CHECK(!ScreenLayerMatches(std::numeric_limits<float>::quiet_NaN(),1.f,1.f,4.f));
}

TEST(reflected_world_rejects_borrowed_shadows_on_hidden_and_nearby_faces)
{
    using DxrReflections::ReflectedBuilding;
    // A generic wall still needs a face check without a world material tag.
    CHECK(!DxrScene::WorldReflectionSurface(0u,true,false,false));
    CHECK(ReflectedBuilding(false,true,false,false,false));
    CHECK(ReflectedBuilding(true,false,false,false,false));
    CHECK(!ReflectedBuilding(false,false,false,false,false));
    CHECK(!ReflectedBuilding(false,true,true,false,false));
    CHECK(!ReflectedBuilding(false,true,false,true,false));
    CHECK(!ReflectedBuilding(false,true,false,false,true));
    using DxrReflections::ReflectedWorldCacheWeight;
    CHECK(ReflectedWorldCacheWeight(2.f,1.f,false) == 1.f);
    CHECK(ReflectedWorldCacheWeight(2.f,-1.f,false) == 0.f);
    CHECK(ReflectedWorldCacheWeight(12.f,0.f,false) == 0.f);
    CHECK(ReflectedWorldCacheWeight(40.f,-1.f) == 0.f);
    CHECK(ReflectedWorldCacheWeight(20.f,0.f) == 0.f);
    CHECK(ReflectedWorldCacheWeight(4.f,1.f) == 0.f);
    CHECK(ReflectedWorldCacheWeight(6.f,1.f) == 0.5f);
    CHECK(ReflectedWorldCacheWeight(8.f,1.f) == 1.f);
}

TEST(reflected_room_lighting_depends_on_the_pane_and_travel_only)
{
    using DxrReflections::FacadeLightingStrength;
    using DxrReflections::FacadeScreenWeight;
    // The same pane can see a ceiling, a wall and a floor. A camera
    // occluder must not select a different policy at their junction.
    for (float roughness : {0.12f,31.f / 255.f})
        for (float receiverZ : {-0.15f,0.f,0.15f})
        {
            const float strength = FacadeLightingStrength(receiverZ,roughness);
            CHECK(strength == 1.f);
            CHECK(FacadeScreenWeight(strength,1.5f) == 0.f);
            CHECK(FacadeScreenWeight(strength,4.f) == 0.f);
            CHECK(FacadeScreenWeight(strength,6.f) == 0.5f);
            CHECK(FacadeScreenWeight(strength,8.f) == 1.f);
        }
    const float tilted = FacadeLightingStrength(0.2f,0.12f);
    CHECK(tilted > 0.f && tilted < 1.f);
    CHECK(tilted == FacadeLightingStrength(-0.2f,0.12f));
    CHECK(FacadeScreenWeight(0.f,2.f) == 1.f);
}

TEST(short_screen_contacts_cannot_replace_the_local_facade_blend)
{
    using namespace DxrReflections;
    for (float z : {-1.f,-0.25f,-0.24f,0.f,0.2f,0.25f,1.f})
        for (unsigned byte = 0; byte <= 255; ++byte)
        {
            const float rough = float(byte) / 255.f;
            const float strength = FacadeLightingStrength(z,rough);
            // Both the short hybrid probe and the full contact search
            // finish before the local contribution fades to zero.
            CHECK(MayNeedFacadeLighting(z,rough) == (FacadeScreenWeight(strength,2.f) < 1.f));
            CHECK(MayNeedFacadeLighting(z,rough) == (FacadeScreenWeight(strength,6.f) < 1.f));
        }
    CHECK(!MayNeedFacadeLighting(0.f,0.22f));
    CHECK(FacadeLightingStrength(0.f,0.22f) == 0.f);
}

TEST(rebuilt_lamp_sampling_keeps_the_mean_without_blank_draws_from_weak_lamps)
{
    using namespace DxrReflections;
    CHECK(!RankedLampVisible(0.002f));
    CHECK(RankedLampVisible(0.0021f));
    // Two eligible lamps of different colours and two clipped sources.
    // Evaluate the distribution exactly, including a non-peak channel.
    struct Lamp { float peak, red, attenuation; };
    const Lamp lamps[] = {{2.f,0.3f,0.25f},{0.5f,0.5f,0.5f},{1.f,1.f,0.002f},{0.01f,0.f,0.1f}};
    float total = 0.f;
    for (auto lamp : lamps)
    {
        const float score = lamp.peak * lamp.attenuation;
        if (RankedLampVisible(score)) total += score;
    }
    CHECK(total == 0.75f);
    float mean = 0.f;
    for (auto lamp : lamps)
    {
        const float score = lamp.peak * lamp.attenuation;
        if (!RankedLampVisible(score)) continue;
        const float scale = SampledLampScale(total,lamp.peak);
        CHECK(lamp.peak * scale == total);
        mean += score / total * lamp.red * scale;
    }
    CHECK(std::abs(mean - (0.3f * 0.25f + 0.5f * 0.5f)) < 1e-6f);
}

TEST(reflected_facade_second_shadow_follows_local_weight_and_fades_before_rank_changes)
{
    using DxrReflections::SecondFacadeShadow;
    CHECK(SecondFacadeShadow(0.f,1.f,0.f,0.f) == 0.f);
    CHECK(SecondFacadeShadow(1.f,0.002f,0.f,0.f) == 0.f);
    CHECK(SecondFacadeShadow(1.f,1.f,0.8f,0.f) == 1.f);
    CHECK(SecondFacadeShadow(0.5f,1.f,0.f,0.25f) == 0.5f);
    CHECK(SecondFacadeShadow(1.f,1.f,0.f,0.375f) == 0.5f);
    CHECK(SecondFacadeShadow(1.f,1.f,0.f,0.5f) == 0.f);
    CHECK(std::abs(SecondFacadeShadow(1.f,1.f,0.9f,0.f) - 0.5f) < 1e-5f);
    CHECK(SecondFacadeShadow(1.f,1.f,1.f,0.f) == 0.f);
}

TEST(ambient_visibility_retains_corner_weights_and_does_not_shift_ordinary_streams)
{
    namespace G = RS::GeometryFlags;
    CHECK(RS::ColourWordsPerTriangle(G::HasUvs) == 0u);
    CHECK(RS::ColourWordsPerTriangle(G::HasColors | G::Tangents) == 3u);
    CHECK(RS::ColourWordsPerTriangle(G::HasColors | G::AmbientVisibility | G::Tangents) == 1u);
    for (unsigned i = 0; i < 1024u; ++i)
        CHECK(RS::PackAmbientCorner(RS::UnpackAmbientCorner(i)) == i);
    const auto word = RS::PackAmbientCorner(0xff0000ffu) | (RS::PackAmbientCorner(0xff00ff00u) << 10u) |
        (RS::PackAmbientCorner(0xffffffffu) << 20u);
    CHECK(RS::UnpackAmbientCorner(word) == 255u);
    CHECK(RS::UnpackAmbientCorner(word >> 10u) == 0xff00u);
    CHECK(RS::UnpackAmbientCorner(word >> 20u) == 0xffffu);
    using DxrReflections::MaterialAmbientLoss;
    RS::Effects fx{};
    const auto& w = fx.AmbientWeights();
    CHECK(MaterialAmbientLoss(0.f,0.f,w[0],w[1],w[2]) == 0.f);
    CHECK(MaterialAmbientLoss(1.f,0.f,0.75f,0.25f,1.f) == 0.25f);
    CHECK(MaterialAmbientLoss(0.f,1.f,0.75f,0.25f,1.f) == 0.75f);
    CHECK(MaterialAmbientLoss(1.f,1.f,1.f,1.f,1.f) == 0.f);
}

TEST(scene_direct_visibility_matches_deferred_lamp_weights)
{
    using DxrReflections::DirectVisibilityWeight;
    CHECK(DirectVisibilityWeight(0.f,1.f) == 1.f);
    CHECK(DirectVisibilityWeight(1234.f,1.f) == 1.f);
    CHECK(DirectVisibilityWeight(-0.5f,0.f) == 1.f);
    CHECK(DirectVisibilityWeight(-0.5f,1.f) == 0.5f);
    // PS14 writes twice the visibility weight to the FP16 accumulation alpha.
    const auto alpha = [](float z) { return 2.f * DirectVisibilityWeight(-0.5f,1.f-z); };
    CHECK(std::abs(alpha(75.f/255.f) - 1.1719f) < 0.003f);
    CHECK(std::abs(alpha(76.f/255.f) - 1.1758f) < 0.003f);
    CHECK(std::abs(alpha(66.f/255.f) - 1.1328f) < 0.003f);
}

TEST(emitter_channel_requires_three_matching_valid_controls)
{
    using namespace DxrReflections;
    for (unsigned i = 0u; i < 256u; ++i)
    {
        const unsigned a = i << 24u;
        const unsigned b = a | 0x005500aau;
        const unsigned c = a | 0x00ffffffu;
        CHECK(EmitterChannel(a,b,c) == (i < 15u ? i : 15u));
        CHECK(EmitterChannel(a ^ 0x01000000u,b,c) == 15u);
        CHECK(EmitterChannel(a,b ^ 0x01000000u,c) == 15u);
        CHECK(EmitterChannel(a,b,c ^ 0x01000000u) == 15u);
    }
    CHECK(EmitterChannel(0xffffffffu,0xffffffffu,0xffffffffu) == 15u);
}

TEST(native_sky_accepts_only_additive_layers_without_glass)
{
    using namespace DxrReflections;
    CHECK(CanOverlaySky(AdditiveSkyOutput,true,1.f,false));
    CHECK(!CanOverlaySky(0u,true,1.f,false));
    CHECK(!CanOverlaySky(AdditiveSkyOutput,false,1.f,false));
    CHECK(!CanOverlaySky(AdditiveSkyOutput,true,0.999f,false));
    CHECK(!CanOverlaySky(AdditiveSkyOutput,true,1.f,true));
    CHECK(EmissionHistory(TransientEmission));

    // Mirror SSR.fx's premultiplied resolve for one channel. The HDR
    // floor must preserve the contribution of mixed solid and sky taps.
    for (float total : {0.25f,1.f,4.f})
        for (float solid : {0.f,0.25f,1.f})
            for (float surface : {0.f,1.f,32.f})
                for (float glow : {0.f,0.01f,1.f,8.f})
                {
                    const float sum = total * (solid * surface + (1.f-solid) * glow);
                    const float weight = std::max(total*solid,sum/32.f);
                    const float alpha = weight/total;
                    const float color = weight > 0.f ? sum/weight : 0.f;
                    CHECK(alpha >= solid && alpha <= 1.f);
                    CHECK(color <= 32.f);
                    CHECK(std::abs(color*alpha - sum/total) < 1e-5f);
                    if (glow == 0.f) CHECK(alpha == solid);
                    if (solid == 0.f && glow <= 0.01f) CHECK(alpha < 0.001f);
                }
}

TEST(transparent_sky_sprites_do_not_replace_the_background_or_double_fog)
{
    using DxrReflections::InvisibleSkyLayer;
    using DxrReflections::SkyLayerScatter;
    CHECK(InvisibleSkyLayer(-1.f,1.f,0.f));
    CHECK(InvisibleSkyLayer(-1.f,0.999f,0.0001f));
    CHECK(!InvisibleSkyLayer(-1.f,1.f,0.01f)); // additive light
    CHECK(!InvisibleSkyLayer(-1.f,0.95f,0.f)); // dark smoke
    CHECK(!InvisibleSkyLayer(5.f,1.f,0.f));
    CHECK(SkyLayerScatter(1.f,true) == 0.f);
    CHECK(SkyLayerScatter(0.75f,true) == 0.25f);
    CHECK(SkyLayerScatter(0.f,true) == 1.f);
    CHECK(SkyLayerScatter(1.f,false) == 1.f);
}

TEST(water_and_glass_keep_uncovered_sky_behind_smoke_and_additive_glows)
{
    using namespace DxrReflections;
    CHECK(!HasReflectionEndpoint(false,-1.f,1.f,0.f));
    CHECK(!HasReflectionEndpoint(false,3.f,0.999f,0.0001f));
    CHECK(HasReflectionEndpoint(false,3.f,1.f,0.5f));
    CHECK(HasReflectionEndpoint(false,3.f,0.75f,0.f));
    CHECK(HasReflectionEndpoint(true,-1.f,1.f,0.f));

    // The existing water can be brighter than the traced radiance limit.
    CHECK(ReplacedWaterColor(16.f,1.f,false) == 0.f);
    CHECK(ReplacedWaterColor(16.f,0.75f,false) == 4.f);
    CHECK(ReplacedWaterColor(16.f,0.f,false) == 16.f);
    CHECK(ReplacedWaterColor(16.f,1.f,true) == 16.f);

    // Air transmits half the foreground light. Background sky already
    // includes air, while a finite object needs the full segment.
    CHECK(ReflectionThroughAir(8.f,2.f,0.5f,0.f,true) == 9.f);
    const float scatter = 2.f * SkyLayerScatter(0.75f,true);
    CHECK(ReflectionThroughAir(6.f,2.f,0.5f,scatter,true) == 7.5f);
    CHECK(ReflectionThroughAir(6.f,2.f,0.5f,2.f,false) == 6.f);
}

TEST(only_opaque_foreground_emission_replaces_surface_motion)
{
    using DxrReflections::EmissionHidesSurface;
    CHECK(EmissionHidesSurface(3.f,5.f,0.f));
    CHECK(!EmissionHidesSurface(3.f,5.f,0.0005f));
    CHECK(!EmissionHidesSurface(3.f,5.f,1.f));
    CHECK(!EmissionHidesSurface(5.f,5.f,0.f));
    CHECK(!EmissionHidesSurface(5.01f,5.f,0.f));
    CHECK(!EmissionHidesSurface(-1.f,5.f,0.f));
    CHECK(!EmissionHidesSurface(3.f,-1.f,0.f));
}

TEST(shared_reflection_stamp_round_trips_through_half_float_channels)
{
    for (unsigned frame : {0u, 1u, 2047u, 2048u, 0x3fffffu, 0x400000u, 0x80000000u, 0xffffffffu})
    {
        const auto stamp = RS::PackReflectionStamp(frame);
        unsigned recovered = 0;
        for (unsigned i = 0; i < 3; ++i)
        {
            const float stored = RS::DecodeHalf(RS::PackHalfUV(stamp.rgb[i]));
            CHECK(stored == stamp.rgb[i]);
            recovered |= unsigned(stored) << (11u * i);
        }
        CHECK(recovered == frame);
    }
}

TEST(screen_reflection_replay_requires_matching_lens_and_pre_fog_contribution)
{
    using namespace DxrReflections;
    for (unsigned mask = 0u; mask < 8u; ++mask)
    {
        const unsigned style = mask | 0xfffffff8u;
        CHECK(EmissionReplayWeight(FirstControlTag,style,true,1.f) == ((mask & 1u) ? 1.f : 0.f));
        CHECK(EmissionReplayWeight(FirstBandTag,style,true,1.f) == ((mask & 2u) ? 1.f : 0.f));
        CHECK(EmissionReplayWeight(SirenTag,style,true,1.f) == ((mask & 4u) ? 1.f : 0.f));
    }
    for (unsigned tag : {0u,1u,FirstLampTag,SirenTag-1u})
        CHECK(EmissionReplayWeight(tag,7u,true,1.f) == 0.f);
    CHECK(EmissionReplayWeight(FirstBandTag-1u,1u,true,0.35f) == 0.35f);
    CHECK(EmissionReplayWeight(FirstLampTag-1u,2u,true,0.5f) == 0.5f);
    CHECK(EmissionReplayWeight(SirenTag,7u,false,1.f) == 0.f);
    CHECK(EmissionReplayWeight(SirenTag,7u,true,0.f) == 0.f);
}

TEST(lighting_depth_tracks_receiver_drift_in_raster_and_clip_space)
{
    using namespace RasterHistory;
    // The camera advanced two metres. A fixed wall was farther away,
    // while an object travelling with the camera stayed at five metres.
    CHECK(ReceiverHistoryDepth(7.f,5.f,0.f,0.f) == 7.f);
    CHECK(ReceiverHistoryDepth(7.f,5.f,0.5f,-0.5f) == 7.f);
    CHECK(ReceiverHistoryDepth(7.f,5.f,0.f,-1.f) == 5.f);
    CHECK(ReceiverHistoryDepth(7.f,5.f,0.75f,0.75f) == 5.f);
    for (float scale : {0.5f,1.f,1.5f})
    {
        CHECK(FollowsCameraProjection(scale*0.5f,-scale*0.5f,scale));
        CHECK(!FollowsCameraProjection(-scale,0.f,scale));
        CHECK(!FollowsCameraProjection(scale*0.75f,scale*0.75f,scale));
    }
    CHECK(!FollowsCameraProjection(0.f,0.f,-1.f));
}

TEST(screen_contact_keeps_the_receiver_offset_before_world_translation)
{
    using DxrReflections::RelativeLightingOrigin;
    constexpr float delta = 0x1p-14f;
    // The two points map to one FP32 coordinate in a distant world cell.
    constexpr float left = RelativeLightingOrigin(0.125f,1.f,1.f);
    constexpr float right = RelativeLightingOrigin(0.125f+delta,1.f,1.f);
    CHECK(right-left == delta);
    CHECK(4096.f+left == 4096.f+right);
    CHECK(RelativeLightingOrigin(0.f,-1.f,30.f) == -0.035f);
    CHECK(RelativeLightingOrigin(0.f,1.f,80.f) == 80.f*0.001f);
}

TEST(screen_contact_rejects_object_drift_independently_of_camera_motion)
{
    using RasterHistory::ScreenContactMatches;
    for (float pan : {-36.f,0.f,12.f})
        for (float jitter : {-0.25f,0.f,0.875f})
        {
            const float x = 132.5f + pan + jitter, y = 80.5f - pan + jitter;
            CHECK(ScreenContactMatches(x,y,x,y));
            CHECK(ScreenContactMatches(x,y,x+0.5f,y-0.5f));
            CHECK(!ScreenContactMatches(x,y,x+1.f,y));
            CHECK(!ScreenContactMatches(x,y,x-0.75f,y+0.75f));
            if (pan != 0.f) CHECK(!ScreenContactMatches(x,y,x-pan,y+pan));
        }
    CHECK(!ScreenContactMatches(0.f,0.f,std::numeric_limits<float>::quiet_NaN(),0.f));
}

TEST(glass_reuse_requires_the_same_half_resolution_texel_after_jitter)
{
    using RasterHistory::SameGlassTexelAxis;
    CHECK(SameGlassTexelAxis(-1.f,1280.f,640.f));
    CHECK(!SameGlassTexelAxis(1.f,1280.f,640.f));
    CHECK(SameGlassTexelAxis(1.f,853.f,426.f));
    CHECK(!SameGlassTexelAxis(1.01f,853.f,426.f));
    CHECK(SameGlassTexelAxis(-0.5f,1.f,1.f));
    CHECK(!SameGlassTexelAxis(0.5f,1.f,1.f));
    // Camera motion alone passes the half-pixel test, but the previous
    // jitter puts the reflection in a different texel.
    CHECK(SameGlassTexelAxis(0.375f,1280.f,640.f));
    CHECK(!SameGlassTexelAxis(0.375f+0.75f,1280.f,640.f));
    CHECK(!SameGlassTexelAxis(std::numeric_limits<float>::quiet_NaN(),1280.f,640.f));
}

TEST(previous_raster_requires_both_the_projection_and_the_jittered_lookup)
{
    using RasterHistory::InsideHistoryAxis;
    for (float extent : {1.f, 533.f, 853.f})
        for (float offset : {-0.375f, 0.f, 0.25f, 0.875f})
            for (float edge : {0.f, extent})
                for (float distance : {-1.f, -0.5f, -0.125f, 0.f, 0.125f, 0.5f, 1.f})
                {
                    const float projection = edge + distance;
                    const float lookup = projection + offset;
                    const bool visible = projection >= 0.f && projection < extent;
                    const bool readable = lookup >= 0.f && lookup < extent;
                    CHECK(InsideHistoryAxis(lookup, extent, offset) == (visible && readable));
                }
}

TEST(saturated_motion_rejects_history_before_jitter_can_cross_the_opposite_edge)
{
    using RasterHistory::MotionWithinViewport;
    using RasterHistory::InsideRaster;
    // A three-quarter pixel jitter shift would hide the disocclusion.
    CHECK(InsideRaster(0.5f + 853.f - 0.75f, 20.5f, 853u, 533u));
    CHECK(InsideRaster(20.5f, 532.5f - 533.f + 0.75f, 853u, 533u));
    CHECK(!MotionWithinViewport(1.f, 0.f));
    CHECK(!MotionWithinViewport(0.f, -1.f));
    CHECK(!MotionWithinViewport(-1.f, 0.f));
    CHECK(!MotionWithinViewport(0.f, 1.f));
    CHECK(!MotionWithinViewport(1.f, 1.f));
    CHECK(!MotionWithinViewport(std::numeric_limits<float>::quiet_NaN(), 0.f));
    CHECK(MotionWithinViewport(-0.99951171875f, 0.99951171875f));
}

TEST(upscale_camera_pan_keeps_disocclusions_outside_history)
{
    using namespace UpscaleInput;
    // At 853x533 a two-pixel pan is a small, valid velocity. The first
    // two pixels still have no previous sample to blend a reflection into.
    const auto visible = [](float x, float y) { return RasterHistory::InsideRaster(x, y, 853u, 533u); };
    CHECK(!AllowReflectionMotion(0, false, 0.01f, visible(1.5f - 2.f, 99.f)));
    CHECK(AllowReflectionMotion(0, false, 0.01f, visible(2.5f - 2.f, 99.f)));
    CHECK(visible(0.f, 0.f));
    CHECK(visible(852.75f, 532.75f));
    CHECK(!visible(853.f, 532.f));
    CHECK(!visible(852.f, 533.f));
    CHECK(!visible(1.f, -0.01f));
    CHECK(!visible(std::numeric_limits<float>::quiet_NaN(), 1.f));
    const auto full = PreviousMotionWindow(853u,533u,1.f,1.f,0.f,0.f);
    CHECK(!InputBorrowInside(0.5f, 20.f, -1, 0, full));
    CHECK(!InputBorrowInside(-0.5f, 20.f, 1, 0, full));
    CHECK(!InputBorrowInside(852.5f, 532.5f, 0, 1, full));
    CHECK(InputBorrowInside(852.5f, 532.5f, -1, -1, full));
}

TEST(upscale_history_keeps_the_zero_based_grid_and_discards_stale_offsets)
{
    using RS::DX12::InputHistory;
    CHECK(!InputHistory{}.Previous(1,false).width);
    InputHistory grid{0,853,533,0.375f,0.25f,true,true};
    const auto prior = grid.Previous(1,false);
    CHECK(prior.lighting && prior.sun && prior.width == 853 && prior.height == 533);
    const float sx = InputHistory::Scale(prior.width,1280);
    const float sy = InputHistory::Scale(prior.height,800);
    CHECK(sx == 853.f / 1280.f && sy == 533.f / 800.f);
    const auto window = UpscaleInput::PreviousMotionWindow(1280,800,sx,sy,prior.offsetX,prior.offsetY);
    CHECK(!UpscaleInput::MotionVisible(1279.5f,400.f,window));
    CHECK(UpscaleInput::MotionVisible(1279.f,400.f,window));
    for (auto stale : {grid.Previous(0,false),grid.Previous(1,true),grid.Previous(2,false)})
    {
        CHECK(!stale.width && !stale.height && !stale.offsetX && !stale.offsetY);
        CHECK(!stale.lighting && !stale.sun);
        CHECK(InputHistory::Scale(stale.width,1280) == 1.f);
    }
    grid.lighting = grid.sun = false;
    CHECK(grid.Previous(1,false).width == 853);
    grid.frameId = UINT64_MAX;
    CHECK(!grid.Previous(0,false).width);
}

TEST(upscale_donors_and_reflections_must_fit_the_previous_raster_after_jitter)
{
    using namespace UpscaleInput;
    // At half resolution a previous 0.375 pixel offset excludes the
    // last 0.75 pixels of the current render rectangle.
    const auto reduced = PreviousMotionWindow(1280,800,0.5f,0.5f,0.375f,0.25f);
    CHECK(MotionVisible(1279.f,799.25f,reduced));
    CHECK(!MotionVisible(1279.25f,799.25f,reduced));
    CHECK(!MotionVisible(1279.f,799.5f,reduced));
    CHECK(!InputBorrowInside(1278.5f,799.f,1,0,reduced));
    CHECK(!InputBorrowInside(1279.5f,799.f,-1,0,reduced));
    CHECK(InputBorrowInside(1278.f,798.f,1,1,reduced));
    // Keep both the camera and raster cuts for hosts with negative offsets.
    const auto enlarged = PreviousMotionWindow(640,400,2.f,2.f,-0.5f,0.5f);
    CHECK(!MotionVisible(0.125f,1.f,enlarged));
    CHECK(MotionVisible(0.25f,0.f,enlarged));
    CHECK(!MotionVisible(640.f,1.f,enlarged));
    CHECK(!MotionVisible(1.f,399.75f,enlarged));
    for (float scale : {0.5f,1.f,2.f})
        for (float offset : {-0.75f,0.f,0.25f,0.75f})
        {
            const auto bounds = PreviousMotionWindow(640,400,scale,scale,offset,offset);
            for (float x : {-0.5f,0.f,0.375f,1.f,638.5f,639.f,639.75f,640.f})
            {
                const float old = LightingHistoryPixel(x,scale,offset);
                CHECK(MotionVisible(x,20.f,bounds) == RasterHistory::InsideHistoryAxis(old,640.f*scale,offset));
            }
        }
}

TEST(interpolation_preserves_the_near_side_of_a_glossy_depth_edge)
{
    using namespace UpscaleInput;
    for (unsigned flags : {InputReflection, InputReflection | OutputMasks | InputTransparency})
    {
        for (unsigned farther = 0; farther <= 8; ++farther)
        {
            const bool thin = ThinForeground(farther,5,5,10,10);
            const bool edge = ReflectionSilhouette(flags | InputInterpolation,thin,farther);
            CHECK(AllowReflectionMotion(false,edge,0.f,true) == (farther == 0));
            CHECK(!AllowReflectionMotion(true,edge,0.f,true));
            CHECK(ReflectionSilhouette(flags,thin,farther) == (farther >= 5));
        }
    }
    // At a straight edge only the three taps across it see the road.
    // Keep the masks for a strong reflection even with no motion blend.
    CHECK(!ThinForeground(3,5,5,10,10));
    CHECK(ReflectionCanRaiseMasks(1.f,0.f,0.f,true));
}

TEST(upscale_reflection_motion_ignores_depth_slope_but_preserves_silhouettes)
{
    using namespace UpscaleInput;
    const float depth = 0.95f, tolerance = InputDepthTolerance(depth);
    CHECK(InputDepthTolerance(1.f) == 1e-6f);
    CHECK(!InputForeground(0.f,depth,tolerance));
    CHECK(!InputForeground(depth-tolerance,depth,tolerance));
    CHECK(AllowReflectionMotion(InputForeground(0.949f,depth,tolerance),false,0.f,true));
    CHECK(!AllowReflectionMotion(InputForeground(0.94f,depth,tolerance),false,0.f,true));
    CHECK(!AllowReflectionMotion(0,true,0.f,true));
    // The motion-only path decides whether to fetch the hit before reading alpha.
    CHECK(ReflectionMotionCandidate(0,false,true));
    CHECK(!ReflectionMotionCandidate(1,false,true));
    CHECK(!ReflectionMotionCandidate(0,true,true));
    CHECK(!ReflectionMotionCandidate(0,false,false));
    CHECK(AllowReflectionMotion(0,false,0.099f,true));
    CHECK(!AllowReflectionMotion(0,false,0.1f,true));
    CHECK(!AllowReflectionMotion(0,false,0.f,false));
}

TEST(scene_blas_prebuild_cache_requires_exact_counts_and_flags_even_on_collision)
{
    struct Info { uint64_t ResultDataMaxSizeInBytes, ScratchDataSizeInBytes, update; };
    DxrScene::IndexedBlasSizes<Info,1> sizes;
    uint32_t calls = 0;
    auto query = [&]() { return Info{256,512,++calls}; };
    CHECK(sizes.Get(4,6,0,1,query).update == 1);
    CHECK(sizes.Get(4,6,0,1,query).update == 1);
    CHECK(sizes.Get(4,6,1,1,query).update == 2);
    CHECK(sizes.Get(4,6,1,2,query).update == 3);
    CHECK(sizes.Get(5,6,1,2,query).update == 4);
    CHECK(sizes.Get(5,9,1,2,query).update == 5);
    CHECK(sizes.Get(4,6,0,1,query).update == 6);
    CHECK(sizes.hits == 1 && sizes.queries == 6);
    auto failed = []() { return Info{256,0,0}; };
    CHECK(!sizes.Get(3,3,0,1,failed).ScratchDataSizeInBytes);
    CHECK(sizes.Get(4,6,0,1,query).update == 6);
    CHECK(sizes.Get(3,3,0,1,query).update == 7);
}

TEST(scene_gi_shading_queue_preserves_owner_and_tag_on_partial_tiles)
{
    using namespace DxrReflections;
    CHECK(DiffuseShadeBin(0u) == 0u);
    CHECK(DiffuseShadeBin(NoLightingReceiverTag) == 0u);
    CHECK(DiffuseShadeBin(InvalidDiffuseTag) == 0u);
    CHECK(DiffuseShadeBin(ReusedDiffuseTag) == 0u);
    CHECK(DiffuseShadeBin(ScreenDiffuseTag) == 1u);
    CHECK(DiffuseShadeBin(DiffuseHitTag(0,true,false)) == 2u);
    const auto tag = DiffuseHitTag(65534,true,true);
    CHECK(DiffuseShadeBin(tag) == 3u);
    for (uint32_t lane = 0; lane < 64; ++lane)
    {
        const auto job = (lane << GiCountShift) | tag;
        CHECK((job >> GiCountShift) == lane);
        CHECK((job & 0xffffffu) == tag);
    }
}

TEST(scene_blas_scratch_reuses_only_after_wrap_and_resets_on_growth)
{
    DxrScene::BlasScratch scratch;
    const auto a = scratch.Reserve(257,1024);
    const auto b = scratch.Reserve(512,1024);
    const auto c = scratch.Reserve(900,1024);
    CHECK(a.offset == 0 && !a.barrier);
    CHECK(b.offset == 512 && !b.barrier);
    CHECK(c.offset == 0 && c.barrier);
    scratch = {};
    const auto d = scratch.Reserve(2048,2048);
    CHECK(!d.offset && !d.barrier);
}

TEST(scene_mesh_pool_requests_headroom_even_below_async_release_threshold)
{
    using Kind = DxrScene::MeshBuffer;
    struct Entry { Kind kind; };
    DxrScene::MeshBufferPool<Entry> pool;
    std::vector<Entry> retired;
    CHECK(!pool.NeedsBudget(retired));
    retired.push_back({Kind::None});
    CHECK(!pool.NeedsBudget(retired));
    retired.push_back({Kind::Result});
    retired.push_back({Kind::Vertices});
    retired.push_back({Kind::Bind});
    CHECK(retired.size() < DxrScene::RetiredBatch::MinAsyncCount);
    CHECK(pool.NeedsBudget(retired));
    pool.bytes = pool.Limit;
    CHECK(!pool.NeedsBudget(retired));
}

TEST(scene_mesh_pool_matches_private_buffer_kind_and_size_and_bounds_idle_memory)
{
    using Kind = DxrScene::MeshBuffer;
    DxrScene::MeshBufferPool<std::unique_ptr<int>> pool;
    const auto step = pool.Step;
    auto item = std::make_unique<int>(17);
    CHECK(!pool.Keep(Kind::None,step,item));
    CHECK(!pool.Keep(Kind::Bind,step+1,item));
    CHECK(!pool.Keep(Kind::Bind,0,item));
    CHECK(pool.Keep(Kind::Bind,step,item));
    CHECK(!item && pool.bytes == step);
    CHECK(!pool.Take(Kind::Vertices,step));
    CHECK(!pool.Take(Kind::Bind,2*step));
    auto hit = pool.Take(Kind::Bind,step);
    CHECK(hit && *hit == 17 && !pool.bytes);
    CHECK(!pool.Take(Kind::Bind,step));
    for (uint64_t i=0; i<pool.Limit/(16*step); ++i)
    {
        auto slot = std::make_unique<int>(42);
        CHECK(pool.Keep(Kind::Result,16*step,slot));
    }
    CHECK(!pool.Keep(Kind::Bind,step,hit));
    CHECK(hit && pool.bytes == pool.Limit);
    pool.Clear();
    CHECK(!pool.bytes && !pool.Take(Kind::Result,16*step));
}

TEST(scene_static_blas_packing_preserves_alignment_and_fills_gaps_without_reusing_live_ranges)
{
    using Pages = DxrScene::StaticBlasPages;
    Pages pages;
    CHECK(!pages.Reserve(0));
    CHECK(!pages.Reserve(UINT64_MAX));
    const auto first = pages.Reserve(257);
    CHECK(first && first->page == 0 && first->offset == 0);
    const auto second = pages.Reserve(Pages::Bytes - 511);
    CHECK(second && second->page == 1 && second->offset == 0);
    const auto fill = pages.Reserve(Pages::Bytes - 512);
    CHECK(fill && fill->page == 0 && fill->offset == 512);
    const auto last = pages.Reserve(1);
    CHECK(last && last->page == 1 && last->offset == Pages::Bytes - 256);
    CHECK(pages.count == 2);
    for (uint32_t i = 2; i < RS::MaxNewMeshes; ++i)
    {
        const auto whole = pages.Reserve(Pages::Bytes);
        CHECK(whole && whole->page == i && whole->offset == 0);
    }
    CHECK(!pages.Reserve(1));
}

TEST(scene_upload_cursor_separates_packet_slots_and_preserves_space_after_overflow)
{
    DxrScene::SceneUploadCursor cursor;
    constexpr auto bytes = DxrScene::SceneUploadCursor::SlotBytes;
    CHECK(cursor.Reserve<16>(0,20) == 0u);
    CHECK(cursor.Reserve<512>(0,31) == 512u);
    CHECK(cursor.Reserve<16>(0,64) == 544u);
    CHECK(!cursor.Reserve<512>(0,UINT64_MAX));
    CHECK(!cursor.Reserve<16>(3,1));
    CHECK(cursor.Reserve<16>(0,bytes-608) == 608u);
    CHECK(!cursor.Reserve<16>(0,1));
    cursor = {};
    CHECK(cursor.Reserve<512>(2,bytes) == 2*bytes);
}

TEST(scene_octahedral_projection_ignores_scale_and_guards_degenerate_faces)
{
    CHECK(RS::PackOctNormal(0.f,0.f,1.f) == 0x80008000u);
    CHECK(RS::PackOctNormal(1.f,0.f,0.f) == 0x8000ffffu);
    CHECK(RS::PackOctNormal(1.f,-2.f,-3.f) == RS::PackOctNormal(4.f,-8.f,-12.f));
    CHECK(RS::PackOctNormal(0.f,0.f,1e-9f) == 0x7fff7fffu);
    CHECK(RS::PackOctNormal(0.f,0.f,std::numeric_limits<float>::infinity()) == 0x7fff7fffu);
}

TEST(scene_half_uvs_round_to_even_and_preserve_every_finite_value)
{
    for (uint32_t h = 0; h < 65536; ++h)
    {
        const float value = RS::DecodeHalf(h | 0xdead0000u);
        if ((h & 0x7c00u) == 0x7c00u)
        {
            CHECK(!std::isfinite(value));
            CHECK(RS::PackHalfUV(value) == 0u);
        }
        else CHECK(RS::PackHalfUV(value) == h);
    }
    CHECK(RS::PackHalfUV(0x1p-25f) == 0u);
    CHECK(RS::PackHalfUV(3.f*0x1p-25f) == 2u);
    CHECK(RS::PackHalfUV(0x1p-14f - 0x1p-25f) == 0x0400u);
    CHECK(RS::PackHalf2(1.f+0x1p-11f,1.f+3.f*0x1p-11f) == 0x3c023c00u);
    CHECK(RS::PackHalf2(1e8f,-1e8f) == 0xfbff7bffu);
    CHECK(!RS::FiniteHalf2(0x3c007e00u));
    CHECK(RS::SanitizeHalfUVs(0x3c007e00u) == 0x3c000000u);
    CHECK(RS::SanitizeHalfUVs(0xfc003c00u) == 0x3c00u);
}

TEST(scene_geometry_records_validate_streams_before_advancing)
{
    namespace F = RS::GeometryFlags;
    auto packet = std::make_unique<RS::Packet>();
    RS::Geometry mesh{1,3,3,0,0};
    std::array<float,9> vertices{};
    std::array<uint32_t,3> indices{0,1,2};
    size_t written = 0;
    CHECK(RS::AppendGeometry(*packet,written,mesh,{RS::Raw(vertices),RS::Raw(indices)}));
    packet->GeometryBytes = uint32_t(written);
    size_t pos = 0;
    RS::Geometry record{};
    const uint8_t* data = nullptr;
    --packet->GeometryBytes;
    CHECK(!RS::ReadGeometry(*packet,pos,record,data) && !data && !pos);
    ++packet->GeometryBytes;
    CHECK(RS::ReadGeometry(*packet,pos,record,data) && pos == written);
    CHECK(data == packet->GeometryData + sizeof(mesh));
    CHECK(RS::ValidTriangle(record,2,0,1));
    CHECK(!RS::ValidTriangle(record,3,0,1));
    CHECK(!RS::ValidTriangle(record,0,UINT32_MAX,1));
    CHECK(!RS::ValidTriangle(record,0,1,3));
    mesh.Flags = F::UnitUV;
    CHECK(!RS::ValidGeometry(mesh));
    mesh.Flags = F::Dynamic | F::VertexUpdate;
    CHECK(!RS::ValidGeometry(mesh));
    mesh.Reserved = 192;
    CHECK(RS::ValidGeometry(mesh));
    mesh.Flags |= F::Deform;
    CHECK(!RS::ValidGeometry(mesh));
    mesh.Reserved = 8;
    CHECK(RS::ValidGeometry(mesh));
    mesh.Flags |= F::HasNormals;
    CHECK(!RS::ValidGeometry(mesh));
}

TEST(local_memory_budget_accounts_for_single_motion_and_paired_masks)
{
    CHECK(RS::FitsLocalBudget(150, 100, 50, 1));
    CHECK(!RS::FitsLocalBudget(149, 100, 50, 1));
    CHECK(!RS::FitsLocalBudget(150, 100, 50, 2));
    CHECK(RS::FitsLocalBudget(0, 100, 50, 1));
    CHECK(RS::FitsLocalBudget(0, 100, 50, 2));
    CHECK(RS::FitsLocalBudget(200, 100, 50, 2));
    CHECK(!RS::FitsLocalBudget(199, 100, 50, 2));
    CHECK(!RS::FitsLocalBudget(100, 101, 50, 2));
    CHECK(!RS::FitsLocalBudget(200, 100, UINT64_MAX, 2));
}

TEST(scene_blas_budget_uses_the_render_adapter_and_preserves_overrides)
{
    constexpr uint64_t mib = 1ull << 20;
    CHECK(RS::SelectBlasBudgetMiB(0, 0) == RS::DefaultBlasBudgetMiB);
    CHECK(RS::SelectBlasBudgetMiB(0, 6500 * mib - 1) == 512);
    CHECK(RS::SelectBlasBudgetMiB(0, 6500 * mib) == 768);
    CHECK(RS::SelectBlasBudgetMiB(0, 8192 * mib) == 768);
    CHECK(RS::SelectBlasBudgetMiB(0, 10000 * mib - 1) == 768);
    CHECK(RS::SelectBlasBudgetMiB(0, 10000 * mib) == 1024);
    CHECK(RS::SelectBlasBudgetMiB(0, 14000 * mib - 1) == 1024);
    CHECK(RS::SelectBlasBudgetMiB(0, 14000 * mib) == 1536);
    CHECK(RS::SelectBlasBudgetMiB(-1, 18378 * mib) == 1536);
    CHECK(RS::SelectBlasBudgetMiB(1, 0) == RS::MinBlasBudgetMiB);
    CHECK(RS::SelectBlasBudgetMiB(384, 18378 * mib) == 384);
    CHECK(RS::SelectBlasBudgetMiB(4096, 4096 * mib) == RS::MaxBlasBudgetMiB);
}

TEST(texture_cache_reuses_native_detail_without_blocking_promotions)
{
    CHECK(RS::HighestUsefulTier(64, 32) == 0);
    CHECK(RS::HighestUsefulTier(32, 65) == 1);
    CHECK(RS::HighestUsefulTier(128, 128) == 1);
    CHECK(RS::HighestUsefulTier(129, 32) == 2);
    CHECK(RS::HighestUsefulTier(16, 256) == 2);
    CHECK(RS::HighestUsefulTier(257, 256) == 3);
    CHECK(RS::HighestUsefulTier(4096, 4096) == 3);
    for (uint32_t highest = 0; highest < RS::TextureTierCount; ++highest)
        for (uint32_t level = 0; level <= highest; ++level)
            for (uint32_t requested = 0; requested < RS::TextureTierCount; ++requested)
                CHECK((RS::CachedTextureDetail(level, highest) >= requested) ==
                    (level >= (std::min)(highest, requested)));
}

TEST(compressed_texture_streaming_checks_native_levels_and_cost_before_copy)
{
    namespace T = RS::TextureFlags;
    const RS::TextureRecord bc{0,1024,1024,T::Bc1};
    const auto single = RS::PlanCompressedUpload(bc,1);
    CHECK(single.levels == 1 && single.bytes == 524288 && single.cost == 2);
    CHECK(!single.Fits(single.bytes,1));
    CHECK(!single.Fits(single.bytes-1,2));
    CHECK(single.Fits(single.bytes,2));
    const auto chain = RS::PlanCompressedUpload(bc,16);
    CHECK(chain.levels == 11 && chain.bytes > single.bytes);
    CHECK(!chain.Fits(single.bytes,2));
    const auto narrow = RS::PlanCompressedUpload({0,8,4,T::Bc3},12);
    CHECK(narrow.levels == 4 && narrow.bytes == 80 && narrow.cost == 1);
    CHECK(narrow.Fits(80,1));
    CHECK(!RS::PlanCompressedUpload(bc,0).Fits(524288,2));
    CHECK(!RS::PlanCompressedUpload({0,8,4,T::Srgb},1).Fits(1024,2));
}

TEST(scene_texture_uploads_validate_the_whole_chain_before_advancing)
{
    namespace T = RS::TextureFlags;
    auto packet = std::make_unique<RS::Packet>();
    constexpr auto budget = RS::DefaultBlasBudgetMiB;
    packet->Frame.BlasBudgetMiB = budget;
    RS::TextureRecord bc{1,8,4,T::Bc1 | (12u << T::MipShift)};
    CHECK(RS::TextureUploadLevels(bc) == 4);
    CHECK(RS::TexturePayloadBytes(bc) == 40); // two blocks followed by three single blocks
    std::array<uint8_t,40> pixels{};
    CHECK(RS::AppendTexture(*packet,bc,RS::Raw(pixels)));
    RS::TextureRecord rgba{2,5,2,T::Srgb};
    CHECK(RS::TextureUploadLevels(rgba) == 1);
    CHECK(RS::AppendTexture(*packet,rgba,RS::Raw(pixels)));
    size_t pos = 0;
    RS::TextureUpload upload{};
    CHECK(RS::ReadTexture(*packet,budget,pos,upload));
    CHECK(upload.offset == sizeof(bc) && upload.bytes == pixels.size());
    const auto second = pos;
    --packet->TextureBytes;
    CHECK(!RS::ReadTexture(*packet,budget,pos,upload) && pos == second);
    ++packet->TextureBytes;
    CHECK(RS::ReadTexture(*packet,budget,pos,upload));
    CHECK(upload.record.Slot == 2 && pos == packet->TextureBytes);
    CHECK(!RS::ReadTexture(*packet,budget,pos,upload));
    bc.Flags = T::Bc3;
    CHECK(RS::TextureUploadLevels(bc) == 1 && RS::TexturePayloadBytes(bc) == 32);
}

TEST(texture_cache_checks_every_byte_across_slots_and_never_owns_an_evicted_image)
{
    DxrScene::TextureContents<unsigned> cache;
    RS::TextureRecord record{1,8,8,0};
    std::array<uint8_t,256> pixels{};
    unsigned created = 0;
    auto get = [&] {
        return cache.Resolve(record,pixels.data(),uint32_t(pixels.size()),
            [&] { return std::make_shared<unsigned>(++created); });
    };
    auto first = get();
    ++record.Slot;
    CHECK(get() == first && created == 1);
    // Not among the sampled words, so this reaches the full comparison.
    pixels[9] = 1;
    auto second = get();
    CHECK(second != first && created == 2);
    record.Flags = RS::TextureFlags::Srgb;
    auto encoded = get();
    CHECK(encoded != second);
    record.Width = 4;
    record.Height = 16;
    auto reshaped = get();
    CHECK(reshaped != encoded && created == 4);
    std::weak_ptr<unsigned> expired = reshaped;
    reshaped.reset();
    CHECK(expired.expired());
    auto fresh = get();
    CHECK(*fresh == 5);
    cache.Clear();
    CHECK(get() != fresh && created == 6);
}

TEST(texture_priority_follows_the_last_user_across_tick_wrap)
{
    DxrScene::TextureAge age;
    constexpr auto start = UINT32_MAX-50u;
    CHECK(!age.Touch(start));
    CHECK(!age.Cool(start+age.Idle-1));
    CHECK(age.Cool(start+age.Idle));
    CHECK(!age.Cool(start+age.Idle+1));
    CHECK(age.Touch(start+age.Idle+1));
    CHECK(!age.Touch(start+age.Idle+1));
    CHECK(!age.Cool(start+2*age.Idle));
}

TEST(scene_texture_allocations_track_replacement_and_failed_queries)
{
    DxrScene::TextureResidency textures;
    constexpr auto last = RS::MaxTextureSlots;
    textures.Set(0,8,65536);
    textures.Set(last-1,1024,131072);
    CHECK(textures.Find(0) == 0 && textures.Find(1) == 1 && textures.Find(last) == last);
    CHECK(textures.Find(last+1) == 0);
    CHECK(textures.payload == 1032 && textures.allocated == 196608 && textures.count == 2);
    textures.Set(0,64,UINT64_MAX);
    CHECK(textures.unknown == 1 && textures.allocated == 131072 && textures.Find(1) == 1);
    textures.Set(0,0,0);
    CHECK(!textures.unknown && !textures.Find(1) && textures.payload == 1024 && textures.count == 1);
    textures.Set(last-1,32,0);
    CHECK(!textures.allocated && textures.unknown == 1);
    textures.Clear();
    CHECK(!textures.count && !textures.unknown && !textures.payload && !textures.Find(last));
}

TEST(scene_auxiliary_textures_keep_each_resident_map_and_validate_damage_rows)
{
    DxrScene::TextureResidency textures;
    auto valid = [&](uint32_t slot) { return textures.Find(slot) != 0; };
    constexpr uint32_t pair = 2u << 16 | 1u;
    CHECK(!RS::FilterTexturePair(pair,valid));
    textures.Set(0,4,65536);
    CHECK(RS::FilterTexturePair(pair,valid) == 1u);
    CHECK(textures.Damage(pair) == pair && !textures.Damage(1u));
    CHECK(textures.Damage((64u << 16) | 1u) && !textures.Damage((65u << 16) | 1u));
    textures.Set(1,4,65536);
    CHECK(RS::FilterTexturePair(pair,valid) == pair);
    textures.Set(0,0,0);
    CHECK(RS::FilterTexturePair(pair,valid) == (2u << 16));
    CHECK(!textures.Damage(pair));
}

TEST(texture_descriptor_heaps_catch_up_independently_across_group_boundaries)
{
    DxrScene::TextureDescriptorVersions scene, first, second;
    std::vector<uint32_t> writes;
    const auto sync = [&](auto& page, bool initialize = false)
    {
        writes.clear();
        page.SyncFrom(scene,initialize,[&](uint32_t slot) { writes.push_back(slot); });
    };
    sync(first,true);
    CHECK(writes.size() == RS::MaxTextureSlots);
    sync(second,true);
    CHECK(writes.size() == RS::MaxTextureSlots);
    sync(first);
    CHECK(writes.empty());

    scene.Mark(63);
    scene.Mark(64);
    scene.Mark(63);
    sync(first);
    CHECK((writes == std::vector<uint32_t>{63,64}));
    scene.Mark(64);
    scene.Mark(RS::MaxTextureSlots-1);
    sync(first);
    CHECK((writes == std::vector<uint32_t>{64,RS::MaxTextureSlots-1}));
    sync(second);
    CHECK((writes == std::vector<uint32_t>{63,64,RS::MaxTextureSlots-1}));
    sync(second);
    CHECK(writes.empty());
    // Recreating the heap invalidates even the untouched null descriptors.
    sync(second,true);
    CHECK(writes.size() == RS::MaxTextureSlots);
}

TEST(scene_texture_updates_skip_gaps_and_merge_across_words)
{
    DxrScene::TextureUpdates updates;
    unsigned calls = 0;
    auto visit = [&](uint32_t first, uint32_t count)
    {
        if (calls == 0) CHECK(first == 0 && count == 1);
        if (calls == 1) CHECK(first == 62 && count == 4);
        if (calls == 2) CHECK(first == RS::MaxTextureSlots-1 && count == 1);
        ++calls;
    };
    updates.ForEachSpan(visit);
    CHECK(calls == 0);
    for (auto slot : {65u,0u,62u,64u,RS::MaxTextureSlots-1,65u,63u})
        updates.Mark(slot);
    updates.ForEachSpan(visit);
    CHECK(calls == 3);
}

TEST(scene_opacity_selectors_handle_cutouts_and_solid_blocks)
{
    using DxrScene::BlockOpacity;
    namespace T = RS::TextureFlags;
    uint8_t block[16]{};
    CHECK(BlockOpacity(block,T::Bc1) == 2u);
    std::memset(block+4,255,4);
    CHECK(BlockOpacity(block,T::Bc1) == 1u);
    block[0] = 1;
    CHECK(BlockOpacity(block,T::Bc1) == 2u);
    for (unsigned i = 0; i < 16; ++i)
    {
        std::memset(block,0,sizeof(block));
        const uint32_t selector = 3u << (2*i);
        std::memcpy(block+4,&selector,4);
        CHECK(BlockOpacity(block,T::Bc1) == 0u);
        for (uint8_t alpha : {0,255})
        {
            block[0] = block[1] = alpha;
            const uint64_t special = uint64_t(alpha ? 6u : 7u) << (3*i);
            std::memcpy(block+2,&special,6);
            CHECK(BlockOpacity(block,T::Bc3) == 0u);
            const uint64_t same = uint64_t(alpha ? 7u : 6u) << (3*i);
            std::memcpy(block+2,&same,6);
            CHECK(BlockOpacity(block,T::Bc3) == (alpha ? 2u : 1u));
        }
    }
    std::memset(block,255,8);
    CHECK(BlockOpacity(block,T::Bc2) == 2u);
    block[7] = 0;
    CHECK(BlockOpacity(block,T::Bc2) == 0u);
}

TEST(scene_opacity_map_matches_wrapped_bilinear_footprints)
{
    for (int w : {1,2,7,8,11,32})
        for (int h : {1,3,8,13,16})
        {
            auto state = [](unsigned x, unsigned y) { return x || y ? 2u : 1u; };
            uint32_t words[4]{};
            DxrScene::BuildOpacityMap(words,w,h,state);
            for (int y = 0; y < 8; ++y)
                for (int x = 0; x < 8; ++x)
                {
                    unsigned expected = 3u;
                    for (int j = y*h/8-1; j <= ((y+1)*h+7)/8; ++j)
                        for (int i = x*w/8-1; i <= ((x+1)*w+7)/8; ++i)
                            expected &= state((i+w)%w,(j+h)%h);
                    CHECK(((words[y/2] >> (2*(x+8*(y&1)))) & 3u) == expected);
                }
        }
}

TEST(scene_opacity_requires_agreement_through_the_last_cutout_mip)
{
    namespace T = RS::TextureFlags;
    RS::TextureRecord bc{1,8,8,T::Bc1 | (4u << T::MipShift)};
    uint8_t chain[32+8+8+8]{};
    uint32_t words[4]{};
    std::memset(chain+48+4,255,4); // level 3 is outside the cutout filter
    DxrScene::BuildTextureOpacity(words,bc,chain,4);
    for (auto word : words) CHECK(word == 0xaaaaaaaau);
    std::memset(chain+40+4,255,4); // level 2 disagrees with the base
    DxrScene::BuildTextureOpacity(words,bc,chain,4);
    for (auto word : words) CHECK(!word);

    RS::TextureRecord rgba{1,32,1,0};
    uint8_t pixels[32*4];
    std::memset(pixels,255,sizeof(pixels));
    pixels[29*4+3] = 0; // wrapped neighbour at level 2
    DxrScene::BuildTextureOpacity(words,rgba,pixels,1);
    CHECK((words[0] & 3u) == 2u);
    DxrScene::BuildTextureOpacity(words,rgba,pixels,6);
    CHECK((words[0] & 3u) == 0u && ((words[0] >> 8) & 3u) == 2u);
}

TEST(scene_opacity_wraps_non_aligned_compressed_mip_edges)
{
    for (unsigned width : {1u,2u,5u,6u,11u,32u,65u})
        for (unsigned x=0; x<8; ++x)
        {
            const auto span = DxrScene::OpacityInterval(x,width,0,true);
            const auto blocks = (width+3)/4;
            CHECK(span.count <= blocks && span.first < blocks);
            for (auto i = width + x*width/8-1; i <= width + ((x+1)*width+7)/8; ++i)
                CHECK(((i % width)/4 + blocks - span.first) % blocks < span.count);
        }
}

TEST(scene_release_requires_room_for_one_overlapping_epoch)
{
    using DxrScene::CanDeferSceneRelease;
    constexpr uint64_t mib = 1ull << 20;
    CHECK(CanDeferSceneRelease(1024*mib,768*mib,false));
    CHECK(!CanDeferSceneRelease(1024*mib,768*mib+1,false));
    CHECK(!CanDeferSceneRelease(0,512*mib,false));
    CHECK(!CanDeferSceneRelease(2048*mib,0,false));
    CHECK(!CanDeferSceneRelease(2048*mib,512*mib,true));
}

TEST(scene_retirement_detaches_only_complete_fence_groups_with_known_sizes)
{
    using DxrScene::RetiredBatch;
    struct Resource { uint64_t readyFence, bytes; };
    constexpr uint64_t mib = 1ull << 20;
    // The BLAS estimate includes both dynamic buffers. They retire with
    // the same fence and contribute two references, but no extra bytes.
    std::vector<Resource> resources(RetiredBatch::MinAsyncCount - 3, Resource{7, mib});
    resources.push_back({8, 3*mib});
    resources.push_back({8, 0});
    resources.push_back({8, 0});
    resources.push_back({9, UINT64_MAX});
    resources.push_back({9, mib});
    CHECK(RetiredBatch::Completed(resources,6).count == 0);
    const auto small = RetiredBatch::Completed(resources,7);
    CHECK(small.count == RetiredBatch::MinAsyncCount - 3);
    CHECK(!small.CanDefer(1024*mib,false));
    const auto ready = RetiredBatch::Completed(resources,8);
    CHECK(ready.count == RetiredBatch::MinAsyncCount);
    CHECK(ready.bytes == ready.count*mib);
    CHECK(ready.unknown == 0);
    const auto budget = ready.bytes + 256*mib;
    CHECK(ready.CanDefer(budget,false));
    CHECK(!ready.CanDefer(budget-1,false));
    CHECK(!ready.CanDefer(budget,true));
    const auto all = RetiredBatch::Completed(resources,9);
    CHECK(all.count == resources.size());
    CHECK(all.bytes == ready.bytes + mib);
    CHECK(all.unknown == 1);
    CHECK(!all.CanDefer(1024*mib,false));
}

TEST(smooth_reflection_fill_keeps_the_receiver_across_checker_phases)
{
    using namespace DxrReflections;
    for (unsigned code = 0; code < 255u; ++code)
    {
        const float rough = float(code) / 255.0f;
        CHECK(PreserveFillNormal(rough,0u) == (code < 64u));
        for (float tag : {rough,-rough,-1.f-rough})
        {
            const float stored = std::abs(RS::DecodeHalf(RS::PackHalfUV(tag)));
            CHECK(PreserveFillNormal(stored - std::floor(stored),0u) == PreserveFillNormal(rough,0u));
        }
        CHECK(!PreserveFillNormal(rough,DisableCloseReflection));
    }
    CHECK(CompatibleFillNormal(1.0f));
    CHECK(CompatibleFillNormal(0.92f));
    CHECK(!CompatibleFillNormal(0.91f));
    CHECK(!CompatibleFillNormal(-1.0f));
}

TEST(only_always_traced_world_receivers_bypass_the_adaptive_schedule)
{
    using namespace DxrReflections;
    for (unsigned code = 0; code < 256; ++code)
    {
        const float rough = float(code)/255.f;
        CHECK(CanSkipReflectionSchedule(true,false,rough) == (code <= 25u));
        CHECK(!CanSkipReflectionSchedule(true,true,rough));
        CHECK(!CanSkipReflectionSchedule(false,false,rough));
        CHECK(!CanSkipReflectionSchedule(false,true,rough));
    }
    CHECK(!CanSkipReflectionSchedule(true,false,0.10f));
}

TEST(fixed_coat_sampling_follows_lights_on_both_checker_phases)
{
    using namespace DxrReflections;
    for (unsigned frame = 0; frame < 8; ++frame)
    {
        const bool hole = CheckerHole(3,2,frame);
        const bool centre = CoatCentrePhase(3,2,frame,true);
        CHECK(centre == (frame == 2 || frame == 3));
        CHECK(CoatCentrePhase(3,2,frame,false) == (frame % 4 == 1));
        CHECK(NeedsFixedEmitterHistory(hole,false,1.f,centre) == (hole || !centre));
        CHECK(NeedsFixedEmitterHistory(false,false,0.5f,centre) == !centre);
        CHECK(NeedsFixedEmitterHistory(hole,false,0.f,centre) == hole);
        CHECK(!NeedsFixedEmitterHistory(hole,true,0.f,centre));
    }
}

TEST(scene_checker_axial_taps_use_the_opposite_phase)
{
    using namespace DxrReflections;
    for (unsigned y = 1; y < 9; ++y)
        for (unsigned x = 1; x < 9; ++x)
        {
            CHECK(CheckerHole(x,y,0) != CheckerHole(x,y,1));
            const unsigned phase = CheckerHole(x,y,0) ? 0u : 1u;
            CHECK(!CheckerHole(x-1,y,phase));
            CHECK(!CheckerHole(x+1,y,phase));
            CHECK(!CheckerHole(x,y-1,phase));
            CHECK(!CheckerHole(x,y+1,phase));
        }
}

TEST(checker_recovery_only_uses_diagonal_anchors_at_mixed_rates)
{
    using namespace DxrReflections;
    for (unsigned y = 1; y < 9; ++y)
        for (unsigned x = 1; x < 9; ++x)
        {
            const bool diagonal = RetryCheckerFill(x,y,1,true,true);
            CHECK(diagonal == (x % 2u == 1u && y % 2u == 1u));
            CHECK(!RetryCheckerFill(x,y,1,false,true));
            CHECK(!RetryCheckerFill(x,y,1,true,false));
            CHECK(!RetryCheckerFill(x,y,2,true,true));
            CHECK(!RetryCheckerFill(x,y,4,true,true));
            if (!diagonal) continue;
            CHECK(CheckerHole(x,y,1u));
            for (unsigned u : {x-1u,x+1u})
                for (unsigned v : {y-1u,y+1u})
                    CHECK((u % 2u == 0u) && (v % 2u == 0u));
        }
}

TEST(scene_rebuilt_light_keys_separate_diffuse_reflection_and_glass)
{
    using DxrReflections::RebuiltLightSalt;
    using DxrReflections::ScreenLightSalt;
    // The distant cache shares the same texture and key format as screen lighting.
    std::array<unsigned,7> salts{
        RebuiltLightSalt(false,false),RebuiltLightSalt(true,false),RebuiltLightSalt(true,true),
        ScreenLightSalt(false,false),ScreenLightSalt(false,true),
        ScreenLightSalt(true,false),ScreenLightSalt(true,true)};
    std::sort(salts.begin(),salts.end());
    CHECK(std::adjacent_find(salts.begin(),salts.end()) == salts.end());
}

TEST(scene_radiance_rejects_mismatched_colour_and_stamp)
{
    using namespace DxrReflections;
    constexpr unsigned key = 0xfff12345u;
    constexpr unsigned now = RadianceTime(6u);
    constexpr unsigned tag = ScreenRadianceTag(key,now);
    constexpr unsigned colour = (tag << 18u) | 0x1234u;
    constexpr unsigned stamp = (now << 14u) | tag;
    CHECK(ValidRadiance(colour,stamp,tag,now+7u,7u));
    CHECK(!ValidRadiance(colour,stamp,tag,now+8u,7u));
    CHECK(!ValidRadiance(colour,stamp,tag,now-1u,7u));
    CHECK(!ValidRadiance(colour,stamp ^ 1u,tag,now,7u));
    CHECK(!ValidRadiance(colour ^ (1u << 18u),stamp,tag,now,7u));
    CHECK(!ValidRadiance(colour,stamp,ScreenRadianceTag(key,now+1u),now,7u));
    CHECK(!ValidRadiance(0u,0u,0u,1u,7u));
    CHECK(RadianceTime(RadiancePeriod-1u) == RadiancePeriod);
    CHECK(RadianceTime(RadiancePeriod) == 1u);
}

TEST(scene_raster_guides_follow_active_ray_consumers)
{
    namespace F = RS::ReflectionFlags;
    namespace W = RS::WaterFlags;
    const auto fog = RS::ScreenGuides::Required(F::Fog | F::ScreenGI, W::Shadow | W::Refraction | W::Caustics);
    CHECK(!fog.material && !fog.diffuse && !fog.preFog);
    const auto shadows = RS::ScreenGuides::Required(F::SunShadows | F::LocalShadows, 0);
    CHECK(shadows.material && shadows.diffuse && !shadows.preFog);
    const auto gi = RS::ScreenGuides::Required(F::DiffuseGI, 0);
    CHECK(gi.material && gi.diffuse && gi.preFog);
    const auto water = RS::ScreenGuides::Required(F::Fog, W::Reflection);
    CHECK(water.material && !water.diffuse && water.preFog);
    const auto darkWater = RS::ScreenGuides::Required(F::Fog,W::Reflection | W::Refraction,0.f);
    CHECK(!darkWater.material && !darkWater.diffuse && !darkWater.preFog);
    const auto activeGi = RS::ScreenGuides::Required(F::DiffuseGI,W::Reflection,0.f);
    CHECK(activeGi.material && activeGi.diffuse && activeGi.preFog);
    const auto activeWorld = RS::ScreenGuides::Required(F::Reflections,W::Reflection,0.f);
    CHECK(activeWorld.material && !activeWorld.diffuse && activeWorld.preFog);
    const auto world = RS::ScreenGuides::Required(F::Reflections, 0);
    CHECK(world.material && !world.diffuse && world.preFog);
    constexpr auto probes = F::Reflections | F::Probes;
    CHECK(RS::ScreenGuides::UseEnvironment(probes, 1.f));
    CHECK(RS::ScreenGuides::UseEnvironment(probes, 3.f));
    CHECK(RS::ScreenGuides::UseEnvironment(F::Reflections, 2.f));
    CHECK(!RS::ScreenGuides::UseEnvironment(F::Probes, 1.f));
    CHECK(!RS::ScreenGuides::UseEnvironment(probes, 0.f));
    CHECK(!RS::ScreenGuides::UseEnvironment(probes, 4.f));
    CHECK(!RS::ScreenGuides::UseEnvironment(probes, std::numeric_limits<float>::quiet_NaN()));
}

TEST(skyline_keeps_elevated_intervals_and_rejects_level_sized_bounds)
{
    RenderScene::Skyline skyline{};
    skyline.Add(-2,-2,10,12,12,30);
    CHECK(skyline.spans[0] == skyline.spans[65]);
    CHECK((skyline.spans[0] >> 16u) == 8u*4126u);
    CHECK(skyline.spans[2] == 0);
    skyline.Add(0,0,-10,12,12,0);
    CHECK((skyline.spans[0] & 65535u) == 8u*4106u);
    skyline.Add(0,0,0,384,384,100);
    skyline.Add(0,0,30,60,60,33);
    CHECK(skyline.spans[2] == 0);
    skyline.Add(380,380,0,390,390,30);
    CHECK(skyline.spans[4095] != 0);
}

TEST(environment_age_limits_translation_but_preserves_turns)
{
    float capture[4]{0.f,0.f,0.f,2.f};
    float eye[3]{2.f,0.f,0.f};
    CHECK(RS::ScreenGuides::FreshEnvironment(eye,capture,false));
    CHECK(!RS::ScreenGuides::FreshEnvironment(eye,capture,true));
    capture[3]=3.f;
    CHECK(!RS::ScreenGuides::FreshEnvironment(eye,capture,false));
    eye[0]=0.f;
    CHECK(RS::ScreenGuides::FreshEnvironment(eye,capture,false));
    capture[3]=4.f;
    CHECK(!RS::ScreenGuides::FreshEnvironment(eye,capture,false));
}

TEST(environment_sky_never_crosses_a_cut_on_either_half_rate_frame)
{
    constexpr auto limit = RS::ScreenGuides::MaxEnvironmentAge;
    RS::CameraHistory camera;
    camera.Advance(54,true,true);
    CHECK(camera.AgePlusOne(54,limit) == 1u);
    CHECK(!camera.AgePlusOne(55,limit));
    camera.Advance(55,true,false);
    CHECK(camera.AgePlusOne(54,limit) == 2u);
    camera.Advance(56,true,false);
    CHECK(camera.AgePlusOne(54,limit) == 3u);
    camera.Advance(57,true,false);
    CHECK(!camera.AgePlusOne(54,limit));
    camera.Advance(58,true,true);
    CHECK(!camera.AgePlusOne(57,limit));
    CHECK(!camera.AgePlusOne(56,limit));
    camera.Advance(59,true,false);
    CHECK(!camera.AgePlusOne(57,limit));
    camera.Advance(0xffffffffu,true,true);
    camera.Advance(0,true,false);
    camera.Advance(1,true,false);
    CHECK(!camera.AgePlusOne(0,limit));
    CHECK(camera.AgePlusOne(0xffffffffu,limit) == 3u);
}

TEST(occlusion_rect_keeps_the_first_four_texel_level_on_partial_edge_tiles)
{
    // Compare against direct projection at every level. Include an
    // entire screen edge, a clipped edge and a one-texel dimension.
    const float bounds[] = {-0.25f,0.f,0.125f,0.375f,0.5f,0.999f,1.f,1.25f};
    for (float scale : {0.25f,4.f,5.f,17.25f,213.5f,320.f})
    for (float lo : bounds)
    for (float hi : bounds)
    {
        if (hi < lo) continue;
        const int size = int(std::ceil(scale));
        const auto rect = RS::OcclusionRect::Select(lo,hi,1.f-hi,1.f-lo,scale,scale,size,size,12);
        for (int level = 0; level < 12; ++level)
        {
            const int step = 1 << level;
            const auto texel = [&](float uv) {
                return std::clamp(int(uv * scale / float(step)),0,(size - 1) / step);
            };
            const int x0 = texel(lo), x1 = texel(hi), y0 = texel(1.f-hi), y1 = texel(1.f-lo);
            if (x1 - x0 >= 4 || y1 - y0 >= 4) continue;
            CHECK(rect.level == level);
            CHECK(rect.x0 == x0 && rect.x1 == x1 && rect.y0 == y0 && rect.y1 == y1);
            break;
        }
    }
    const auto limited = RS::OcclusionRect::Select(0.f,1.f,0.f,1.f,320.f,199.25f,320,200,2);
    CHECK(limited.level == 1 && limited.x1 == 159 && limited.y1 == 99);
}

TEST(occlusion_needs_all_draws_to_prove_invisibility)
{
    RS::OcclusionBatch samples;
    CHECK(samples.VisiblePixels() == -1);
    samples.issued = 2;
    samples.Collect(0u);
    CHECK(samples.VisiblePixels() == -1);
    samples.Collect(0u);
    CHECK(samples.VisiblePixels() == 0);
    samples.incomplete = true;
    CHECK(samples.VisiblePixels() == -1);
    samples = {};
    samples.issued = 2;
    samples.incomplete = true;
    samples.Collect(0xffffffffu);
    CHECK(samples.VisiblePixels() == -1);
    samples.Collect(2u);
    CHECK(samples.VisiblePixels() == 0x100000001ll);
}

TEST(delayed_water_visibility_must_come_from_the_same_camera_shot)
{
    RS::CameraHistory camera;
    constexpr unsigned limit = 4;
    for (unsigned frame = 10; frame <= 14; ++frame)
        camera.Advance(frame,true,false);
    CHECK(camera.AgePlusOne(10,limit) == 5u);
    camera.Advance(15,true,false);
    CHECK(!camera.AgePlusOne(10,limit));
    camera.Advance(16,true,true);
    camera.Advance(17,true,false);
    CHECK(!camera.AgePlusOne(15,limit));
    CHECK(camera.AgePlusOne(16,limit) == 2u);
    camera.Advance(18,false,false);
    CHECK(!camera.AgePlusOne(18,limit));
    camera.Advance(19,true,false);
    CHECK(!camera.AgePlusOne(17,limit));
    camera.Advance(21,true,false);
    CHECK(!camera.AgePlusOne(19,limit));
}

TEST(environment_hit_reuse_requires_history_and_nearby_capture)
{
    using Guides = RS::ScreenGuides;
    namespace F = RS::ReflectionFlags;
    constexpr auto flags = F::Reflections | F::HistoryValid;
    const float eye[]{10.f,20.f,30.f};
    float capture[]{10.f,20.f,29.f,1.f};
    CHECK(Guides::UseEnvironment(flags, capture[3]));
    CHECK(!Guides::CanReuseEnvironmentHits(flags,false,0,eye,capture));
    CHECK(!Guides::CanReuseEnvironmentHits(F::HistoryValid,true,0,eye,capture));
    CHECK(Guides::CanReuseEnvironmentHits(flags,true,0,eye,capture));
    CHECK(Guides::CanReuseEnvironmentHits(flags,true,6,eye,capture));
    CHECK(!Guides::CanReuseEnvironmentHits(flags,true,7,eye,capture));
    CHECK(Guides::CanReuseEnvironmentHits(flags,true,8,eye,capture));
    CHECK(!Guides::CanReuseEnvironmentHits(F::Reflections,true,0,eye,capture));
    capture[0] += 0.1f;
    CHECK(!Guides::CanReuseEnvironmentHits(flags,true,0,eye,capture));
    CHECK(Guides::UseEnvironment(flags, capture[3]));
    capture[0] = std::numeric_limits<float>::quiet_NaN();
    CHECK(!Guides::CanReuseEnvironmentHits(flags,true,0,eye,capture));
    capture[0] = eye[0];
    capture[3] = 4.f;
    CHECK(!Guides::CanReuseEnvironmentHits(flags,true,0,eye,capture));
    capture[3] = 0.f;
    CHECK(!Guides::CanReuseEnvironmentHits(flags,true,0,eye,capture));
}

TEST(scene_lighting_drops_only_diffuse_gi_when_unavailable)
{
    using DxrReflections::SurfaceLightingFlags;
    constexpr auto gi = RS::ReflectionFlags::DiffuseGI;
    constexpr auto other = (RS::ReflectionFlags::Lighting & ~gi) |
        RS::ReflectionFlags::Reservoirs | RS::ReflectionFlags::ScreenGI | RS::ReflectionFlags::Reflections;
    CHECK(SurfaceLightingFlags(other,true,false) == other);
    CHECK(SurfaceLightingFlags(other | gi,true,false) == (other | gi));
    CHECK(SurfaceLightingFlags(other | gi,false,false) == other);
    CHECK(SurfaceLightingFlags(other | gi,true,true) == other);
    CHECK(SurfaceLightingFlags(gi,false,true) == 0u);
}

TEST(compact_probe_atlas_preserves_wrapping_and_ray_sequence)
{
    using namespace DxrReflections;
    static_assert(ProbeAtlasWidth == 176 && ProbeAtlasHeight == 384 && ProbeSpacing == 4.f);
    CHECK(ProbeColumn(~0u) + 10u == ProbeAtlasWidth - 1u);
    CHECK(ProbeLayer(2) + ProbeRow(~0u, ~0u) == ProbeAtlasHeight - 1u);
    CHECK(ProbeColumn(16u) == 0u && ProbeRow(16u, 8u) == 0u);
    for (unsigned z = 0; z < 8; ++z)
        for (unsigned y = 0; y < 16; ++y)
            for (unsigned x = 0; x < 16; ++x)
            {
                const auto col = ProbeColumn(x), row = ProbeRow(y,z);
                CHECK(col + 10u < ProbeAtlasWidth && row < ProbeAtlasHeight);
                CHECK(ProbeSampleIndex(col,row) == x*9u + (128u + 16u*z + y)*144u);
            }
}

TEST(probe_levels_partition_the_cold_start_ray_budget)
{
    using namespace DxrReflections;
    CHECK(ProbeStep(1u) < ProbeStep(0u) && ProbeStep(0u) < ProbeStep(2u));
    for (unsigned slot = 0; slot < 2048; ++slot)
    {
        unsigned count[3]{};
        for (unsigned tick = 0; tick < 7; ++tick)
        {
            const unsigned level = ProbeTurn(slot,tick);
            CHECK(level < 3);
            ++count[level];
            CHECK(ProbeLayer(level) + ProbeRow(slot/16u,slot/256u) < ProbeAtlasHeight);
        }
        CHECK(count[0] == 2 && count[1] == 4 && count[2] == 1);
    }
}

TEST(probe_corner_tags_match_single_cell_reads_across_zero_and_wrapped_columns)
{
    using namespace DxrReflections;
    for (int low : {-2049,-17,-1,0,15,2047})
    {
        const unsigned x = unsigned(low), y = unsigned(-low-2);
        const unsigned xKeys[] = {ProbeTagX(x),ProbeTagX(x+1u)};
        const unsigned yKeys[] = {ProbeTagY(y),ProbeTagY(y+1u)};
        for (unsigned k = 0; k < 8; ++k)
        {
            const unsigned i = k & 1u, j = (k>>1u) & 1u, z = x + (k>>2u);
            const auto key = xKeys[i] ^ yKeys[j];
            const unsigned salt = 0x713fe5a9u + i + 2u*j;
            const unsigned expected = Hash(salt ^ Hash(x+i) ^ Hash((y+j)*31u) ^ z) & 2047u;
            CHECK(ProbeTagKey(salt,key,z) == expected);
        }
    }
}

TEST(probe_fade_follows_the_completed_atlas_continuously_across_grid_scrolls)
{
    using namespace DxrReflections;
    static_assert(2u*ProbeRadiusXY+2u == 16u && 2u*ProbeRadiusZ+2u == 8u);
    for (unsigned radius : {ProbeRadiusXY,ProbeRadiusZ})
    {
        const float reach = float(radius);
        for (int step = -33; step <= 33; ++step)
        {
            const float eye = float(step)/16.f;
            const int first = int(std::floor(eye)) - int(radius);
            const int last = first + int(2u*radius+1u);
            for (float sign : {-1.f,1.f})
            {
                for (float margin : {-0.25f,0.f,0.0625f,0.25f,0.5f,1.f})
                {
                    const float coord = eye + sign*(reach-margin);
                    const float weight = ProbeAxisWeight(coord,eye*ProbeSpacing,radius);
                    CHECK(weight == std::clamp(2.f*margin,0.f,1.f));
                    if (weight > 0.f)
                        CHECK(int(std::floor(coord)) >= first && int(std::floor(coord))+1 <= last);
                }
            }
        }
        const float wall = reach-0.25f;
        const float a = ProbeAxisWeight(wall,-0.01f,radius);
        const float b = ProbeAxisWeight(wall,0.01f,radius);
        CHECK(b > a && b-a < 0.011f);
    }
}

TEST(receiver_probe_gain_depends_only_on_the_active_diffuse_paths)
{
    using DxrReflections::ReceiverProbeGain;
    for (float coverage : {0.f,0.25f,0.5f,0.75f,1.f})
    {
        CHECK(ReceiverProbeGain(true,coverage) == 0.08f);
        CHECK(std::abs(ReceiverProbeGain(false,coverage) - (0.24f - 0.16f * coverage)) < 1e-6f);
    }
}

TEST(probe_visibility_needs_variance_only_beyond_the_mean_and_margin)
{
    using namespace DxrReflections;
    CHECK(ProbeDepthExcess(0.35f,0.f) == 0.f);
    CHECK(ProbeDepthExcess(2.34f,2.f) < 0.f);
    CHECK(ProbeDepthExcess(2.36f,2.f) > 0.f);
    for (float mean : {0.f,0.25f,1.f,4.f,32.f})
        for (float d : {0.01f,0.35f,1.f,4.f,8.f})
        {
            const auto prior = (std::max)(0.f,d-mean-(std::min)(0.35f,0.12f*ProbeSpacing));
            CHECK((std::max)(0.f,ProbeDepthExcess(d,mean)) == prior);
        }
}

TEST(short_lighting_history_only_follows_active_indirect_passes)
{
    using namespace DxrReflections;
    namespace F = RS::ReflectionFlags;
    static_assert(FlagDiffuseGI == F::DiffuseGI && FlagEmissive == F::Emissive && FlagProbes == F::Probes);
    const auto direct = F::SunShadows | F::LocalShadows | F::Reservoirs | F::AmbientOcclusion;
    CHECK(!UsesIndirectLighting(direct,0u));
    CHECK(!UsesIndirectLighting(F::Fog | F::Reflections | F::ScreenGI | F::HasEmissive,1u));
    CHECK(UsesIndirectLighting(direct | F::DiffuseGI,0u));
    CHECK(!UsesIndirectLighting(F::Emissive,0u));
    CHECK(UsesIndirectLighting(F::Emissive | F::HasEmissive,0u));
    CHECK(UsesIndirectLighting(F::Emissive,1u));
    CHECK(UsesIndirectLighting(F::Probes,0u));
    CHECK(!UsesIndirectLighting(SurfaceLightingFlags(direct | F::DiffuseGI,false,false),0u));
    const auto fallback = SurfaceLightingFlags(direct | F::DiffuseGI | F::Emissive,true,true);
    CHECK(!UsesIndirectLighting(fallback,0u));
    CHECK(UsesIndirectLighting(fallback,1u));
    CHECK(ReceiverCells(1280,800) * 16u == 4096000u);
}

TEST(short_lighting_restarts_after_a_gap_in_emissive_sources)
{
    using namespace DxrReflections;
    namespace F = RS::ReflectionFlags;
    const auto direct = F::SunShadows | F::Emissive;
    bool previous = false;
    auto visit = [&](unsigned mask, unsigned areas, bool resolveWrites)
    {
        CHECK(FiltersLightingOutliers(mask,areas) == resolveWrites);
        const bool active = UsesIndirectLighting(mask,areas);
        const auto mode = ShortLightingMode(active,previous);
        previous = active;
        return mode;
    };
    CHECK(visit(direct,0u,false) == 0u);
    CHECK(visit(direct | F::HasEmissive,0u,true) == SeedShortLighting);
    CHECK(visit(direct | F::HasEmissive,0u,true) == ReuseShortLighting);
    CHECK(visit(direct,0u,false) == 0u);
    CHECK(visit(direct,1u,true) == SeedShortLighting);
    CHECK(visit(direct,1u,true) == ReuseShortLighting);
    CHECK(!FiltersLightingOutliers(direct | F::Probes,0u));
    CHECK(FiltersLightingOutliers(direct | F::DiffuseGI,0u));
}

TEST(scene_resolve_skips_empty_lighting_footprints)
{
    using namespace DxrReflections;
    namespace F = RS::ReflectionFlags;
    static_assert(FlagSunShadows == F::SunShadows && FlagLocalShadows == F::LocalShadows);
    static_assert(FlagAmbientOcclusion == F::AmbientOcclusion && FlagHasEmissive == F::HasEmissive);
    const auto idle = F::SunShadows | F::LocalShadows | F::Emissive | F::Fog;
    CHECK(!HasLightingReceivers(idle,0,0.f,HasSurfaceDispatch));
    CHECK(HasLightingReceivers(idle,0,1.f,SunShadowPass));
    CHECK(HasLightingReceivers(idle,0,0.f,LocalShadowPass));
    CHECK(HasLightingReceivers(idle,1,0.f,0));
    CHECK(HasLightingReceivers(idle | F::HasEmissive,0,0.f,0));
    CHECK(!HasLightingReceivers(F::HasEmissive | F::Fog,1,1.f,LocalShadowPass));
    for (auto flag : {F::AmbientOcclusion,F::DiffuseGI,F::Probes})
        CHECK(HasLightingReceivers(flag,0,0.f,0));
}

TEST(surface_history_stops_at_idle_frames_without_disabling_flash_shadows)
{
    using namespace DxrReflections;
    namespace F = RS::ReflectionFlags;
    static_assert(FlagProbes == F::Probes && FlagEmissive == F::Emissive && FlagDiffuseGI == F::DiffuseGI);
    constexpr auto mask = F::SunShadows | F::LocalShadows | F::Emissive | F::Reflections;
    bool previous = false;
    auto frame = [&](float sun, unsigned passes, unsigned flashes, unsigned areas)
    {
        const auto options = SurfaceFrameOptions(mask,areas,sun,passes,flashes,previous);
        previous = (options & HasSurfaceDispatch) != 0u;
        return options;
    };
    CHECK(frame(1.f,SunShadowPass,0,0) == HasSurfaceDispatch);
    CHECK(frame(1.f,SunShadowPass,0,0) == (HasSurfaceDispatch | HasSurfaceHistory));
    CHECK(frame(0.f,0,0,0) == 0u);
    CHECK(frame(0.f,0,0,0) == 0u);
    CHECK(frame(0.f,LocalShadowPass,0,0) == HasSurfaceDispatch);
    CHECK(frame(0.f,0,0,0) == 0u);
    CHECK(frame(0.f,0,128,0) == HasFlashResolve);
    CHECK(frame(0.f,0,0,1) == HasSurfaceDispatch);
    CHECK(frame(0.f,LocalShadowPass,1,0) == (HasFlashResolve | HasSurfaceDispatch | HasSurfaceHistory));
    CHECK(frame(0.f,0,1,0) == HasFlashResolve);
    CHECK(frame(0.f,LocalShadowPass,1,0) == (HasFlashResolve | HasSurfaceDispatch));
    CHECK(SurfaceFrameOptions(F::SunShadows,0,0.f,0,128,true) == 0u);
    CHECK(SurfaceFrameOptions(F::DiffuseGI,0,0.f,0,0,false) == HasSurfaceDispatch);
}

TEST(scene_direct_lighting_only_reads_dispatched_shadow_passes)
{
    using namespace DxrReflections;
    namespace F = RS::ReflectionFlags;
    constexpr auto both = F::SunShadows | F::LocalShadows;
    CHECK(SurfaceShadowPasses(F::DiffuseGI | F::AmbientOcclusion,1.f) == 0u);
    CHECK(SurfaceShadowPasses(F::SunShadows,0.f) == 0u);
    CHECK(SurfaceShadowPasses(F::SunShadows,1.f) == SunShadowPass);
    CHECK(SurfaceShadowPasses(F::Reservoirs,0.f) == LocalShadowPass);
    CHECK(SurfaceShadowPasses(both,0.f) == LocalShadowPass);
    CHECK(SurfaceShadowPasses(both | F::DiffuseGI,1.f) == (SunShadowPass | LocalShadowPass));
    CHECK(SurfaceShadowPasses(SurfaceLightingFlags(both | F::DiffuseGI,false,false),1.f) ==
        (SunShadowPass | LocalShadowPass));
    CHECK(ReceiverCells(1280,800) * sizeof(PreparedReceiver) == 9216000u);
    CHECK(ReceiverCells(1280,800) * sizeof(SunLighting) == 4096000u);
    CHECK(ReceiverCells(1280,800) * sizeof(LocalLighting) == 8192000u);
    CHECK(ReceiverCells(1280,800) * sizeof(StorefrontEmission) == 6144000u);
    CHECK(ReceiverCells(1279,801) == 640u * 401u);
    CHECK(ReceiverCells(1279,799) == ReceiverCells(1280,800));
}

TEST(sun_lighting_preserves_signed_glass_and_exact_blocker_state)
{
    using namespace DxrReflections;
    for (unsigned state : {0u,0x80000000u,0xffffffffu})
    {
        for (float value : {0.f,-0.f,-0.000123f,0.3f,-1.f,65504.f})
        {
            const unsigned bits = std::bit_cast<unsigned>(value);
            const auto glass = TransmittedSunLighting(bits,bits ^ 0x80000000u,bits,state);
            CHECK(glass.redOrShadow == bits && glass.greenOrBuilding == (bits ^ 0x80000000u));
            CHECK(glass.blueOrTag != SunBlockerTag && glass.blueOrTag == bits);
            CHECK(glass.shadowState == state);
            for (bool building : {false,true})
            {
                const auto shadow = BlockedSunLighting(bits,building,state);
                CHECK(shadow.blueOrTag == SunBlockerTag && shadow.redOrShadow == bits);
                CHECK(shadow.greenOrBuilding == unsigned(building) && shadow.shadowState == state);
            }
        }
        const auto invalid = TransmittedSunLighting(0u,0u,SunBlockerTag,state);
        CHECK(invalid.blueOrTag != SunBlockerTag && !std::isfinite(std::bit_cast<float>(invalid.blueOrTag)));
    }
}

TEST(local_shadow_work_keeps_flashes_separate_and_only_samples_the_tail)
{
    using namespace DxrReflections;
    namespace F = RS::ReflectionFlags;
    namespace L = RS::LightFlags;
    constexpr auto flags = F::LocalShadows | F::Reservoirs | F::SunShadows;
    RS::Light lights[7]{};
    lights[0].Flags = L::Emergency | L::Spot;
    lights[1].Flags = L::Fill;
    lights[2].Flags = L::Window | L::Fill;
    lights[3].Flags = L::OutdoorFill | L::Fill;
    lights[4].Flags = L::Spot;
    lights[5].Flags = L::MovingSource;
    CHECK(!PlanLocalShadows(flags, nullptr, 0).dispatch);
    const auto empty = PlanLocalShadows(flags, lights, 2);
    CHECK(!empty.dispatch && !empty.reservoirs);
    CHECK(SurfaceShadowPasses(flags, 1.f, empty.dispatch) == SunShadowPass);
    CHECK(SurfaceShadowPasses(flags, 0.f, empty.dispatch) == 0u);
    CHECK(PlanLocalShadows(flags, lights, 3).dispatch);
    CHECK(PlanLocalShadows(flags, lights + 3, 1).dispatch);
    CHECK(!PlanLocalShadows(flags, lights, 6).reservoirs);
    const auto full = PlanLocalShadows(flags, lights, 7);
    CHECK(full.dispatch && full.reservoirs);
    CHECK(!PlanLocalShadows(F::LocalShadows, lights, 7).reservoirs);
    CHECK(!PlanLocalShadows(F::SunShadows, lights, 7).dispatch);
    CHECK(!PlanLocalShadows(F::Reservoirs, lights, 4).dispatch);
    CHECK(PlanLocalShadows(F::Reservoirs, lights, 7).reservoirs);
}

TEST(storefront_blur_brings_in_the_first_ring_without_a_brightness_step)
{
    using DxrReflections::PaneNeighbourWeight;
    CHECK(PaneNeighbourWeight(0.f) == 0.f);
    CHECK(PaneNeighbourWeight(0.75f) == 0.f);
    CHECK(PaneNeighbourWeight(0.875f) == 0.5f);
    CHECK(PaneNeighbourWeight(1.f) == 1.f);
    CHECK(PaneNeighbourWeight(8.f) == 1.f);
    // One bright neighbour against a dark centre and three dark taps.
    float previous = 0.f;
    for (unsigned i = 0; i <= 256; ++i)
    {
        const float w = PaneNeighbourWeight(0.75f + float(i)/1024.f);
        const float filtered = 6.f*w/(2.f + 4.f*w);
        CHECK(filtered >= previous && filtered-previous < 0.02f);
        previous = filtered;
    }
    CHECK(previous == 1.f);
}

TEST(storefront_reflection_matches_clear_sheet_transmission)
{
    using DxrReflections::PaneFresnel;
    using DxrReflections::PaneSheetReflection;
    CHECK(std::abs(PaneFresnel(1.f,1.5f) - 0.04f) < 1e-6f);
    CHECK(std::abs(PaneSheetReflection(PaneFresnel(1.f,1.5f)) - 1.f/13.f) < 1e-6f);
    float previous = 0.f;
    for (unsigned i = 0; i <= 100; ++i)
    {
        const float cosine = 1.f - float(i)/100.f;
        const float reflected = PaneSheetReflection(PaneFresnel(cosine,1.5f));
        CHECK(reflected >= previous && reflected <= 1.f);
        CHECK(PaneSheetReflection(PaneFresnel(cosine,1.f)) == 0.f);
        previous = reflected;
    }
    CHECK(std::abs(previous - 1.f) < 1e-6f);
}

TEST(secondary_lighting_reaches_the_unmodified_base_at_the_ray_limit)
{
    using namespace DxrReflections;
    for (float limit : {GlossyTransferLimit,LampTintLimit,InteriorSunTintLimit})
    {
        CHECK(LightingDetailWeight(0.f,limit) == 1.f);
        CHECK(LightingDetailWeight(0.9f*limit,limit) == 1.f);
        CHECK(std::abs(LightingDetailWeight(0.95f*limit,limit)-0.5f) < 1e-5f);
        CHECK(LightingDetailWeight(limit,limit) == 0.f);
        CHECK(LightingDetailWeight(limit+0.01f,limit) == 0.f);
    }
}

TEST(windshield_focus_fades_to_ordinary_transmission_at_probe_limits)
{
    using namespace DxrReflections;
    CHECK(GlassFocusRange(2.5f) == 1.f);
    CHECK(GlassFocusRange(2.75f) == 0.5f);
    CHECK(GlassFocusRange(3.f) == 0.f);
    CHECK(GlassFocusAgreement(0.08f,0.95f) == 1.f);
    CHECK(GlassFocusAgreement(GlassFocusTolerance,1.f) == 0.f);
    CHECK(GlassFocusAgreement(0.f,0.85f) == 0.f);
    float previous = 1.f;
    for (unsigned i = 0; i <= 100; ++i)
    {
        const float t = float(i)/100.f;
        const float weight = GlassFocusAgreement(0.08f + 0.04f*t,0.95f - 0.1f*t);
        CHECK(weight >= 0.f && weight <= previous);
        previous = weight;
    }
}

TEST(storefront_fills_share_one_untinted_pane_without_combining_distinct_emitters)
{
    using DxrReflections::StorefrontBase;
    constexpr unsigned pane = 1u << 15u;
    CHECK(StorefrontBase(0.f,0.f,0.f,0.f,0u) == 0.f);
    CHECK(StorefrontBase(1.f,0.25f,0.f,0.f,pane) == 0.75f);
    CHECK(StorefrontBase(0.f,0.f,1.f,0.25f,pane) == 0.75f);
    CHECK(StorefrontBase(1.f,0.25f,1.f,0.25f,pane) == 0.75f);
    CHECK(StorefrontBase(1.f,0.25f,0.5f,0.5f,pane) == 0.375f);
    CHECK(StorefrontBase(0.5f,0.5f,1.f,0.25f,pane) == 0.375f);
    CHECK(StorefrontBase(1.f,1.f,0.5f,0.5f,pane) == 0.f);
    CHECK(StorefrontBase(1.f,0.25f,0.5f,0.5f,pane | 1u) == 1.f);
}

TEST(storefront_scratch_requires_a_matching_resident_pane_and_drawn_fill)
{
    using DxrReflections::NeedsStorefrontEmission;
    namespace F = RS::ReflectionFlags;
    namespace L = RS::LightFlags;
    constexpr uint32_t flags = F::LocalShadows | F::HasDiffuse | F::Emissive | F::HasEmissive;
    RS::WindowEmitter windows[RS::MaxWindows]{};
    RS::Light lights[2]{};
    auto& fill = lights[1];
    fill.Flags = L::Window | L::Fill;
    auto& pane = windows[RS::MaxWindows - 1];
    pane.Strength = 1.f;
    fill.Pad[1] = float(RS::MaxWindows);
    CHECK(!NeedsStorefrontEmission(flags, lights, 2, windows));
    pane.TextureSlot = 7;
    CHECK(NeedsStorefrontEmission(flags, lights, 2, windows));
    CHECK(!NeedsStorefrontEmission(flags, lights, 1, windows));
    for (auto bit : {F::LocalShadows, F::HasDiffuse, F::Emissive, F::HasEmissive})
        CHECK(!NeedsStorefrontEmission(flags & ~bit, lights, 2, windows));
    fill.Flags |= L::OutdoorFill;
    CHECK(!NeedsStorefrontEmission(flags, lights, 2, windows));
    fill.Flags = L::Window | L::Fill;
    for (float slot : {0.f, 1.f, float(RS::MaxWindows + 1), std::numeric_limits<float>::quiet_NaN()})
    {
        fill.Pad[1] = slot;
        CHECK(!NeedsStorefrontEmission(flags, lights, 2, windows));
    }
}

TEST(scene_receiver_patches_do_not_copy_uv_dependent_finishes)
{
    using namespace DxrReflections;
    const unsigned textured = ReceiverIdentity(17,42,false);
    CHECK(ShareReceiverMaterial(textured,true,0));
    CHECK(!ShareReceiverMaterial(textured,false,0));
    CHECK(!ShareReceiverMaterial(textured,true,18));
    CHECK(!ShareReceiverMaterial(textured,false,18));
    CHECK(ShareReceiverMaterial(ReceiverIdentity(17,0,false),false,0));
    CHECK(!ShareReceiverMaterial(ReceiverIdentity(17,0,true),true,0));
    CHECK(!ShareReceiverMaterial(ReceiverIdentity(17,42,true),false,0));
    for (unsigned film = 1; film <= 31; ++film)
    {
        CHECK(!PbrMapAffectsFinish(film << 27u));
        CHECK(PbrMapAffectsFinish((film << 27u) | 0xff00u));
    }
    for (unsigned profile = 0; profile < 8; ++profile)
    {
        const unsigned base = (profile << 24u) | 0x00ff0000u;
        CHECK(!PbrMapAffectsFinish(base));
        CHECK(!PbrMapAffectsFinish(base | 0x0101u));
        CHECK(PbrMapAffectsFinish(base | 0xffu));
        CHECK(PbrMapAffectsFinish(base | 0xff01u) == (profile == 0 || profile > 4));
    }
}

TEST(scene_solid_emission_keeps_ten_bits_per_hdr_channel)
{
    using DxrReflections::CacheHdrWord;
    CHECK(CacheHdrWord(0,0,0) == 0u);
    CHECK(CacheHdrWord(1023,1023,1023) == 0x3fffffffu);
    // A red peak of 32 used to round to the top 5-bit code and decode to 250.
    const auto peak = unsigned(std::round(std::sqrt(32.f / 33.f) * 1023.f));
    const auto word = CacheHdrWord(peak,512,1);
    CHECK(((word >> 10) & 1023u) == 512u);
    CHECK((word >> 20) == 1u);
    const float r = float(word & 1023u) / 1023.f;
    const float restored = r*r / (1.f - r*r);
    CHECK(std::abs(restored - 32.f) < 1.f);
}

TEST(scene_receiver_materials_keep_identity_and_finish_separate)
{
    using namespace DxrReflections;
    CHECK(ReceiverCells(1,1) == 1u);
    CHECK(ReceiverCells(1919,1079) == 960u*540u);
    CHECK(ReceiverCells(1920,1080) == 960u*540u);
    const unsigned key = ReceiverIdentity(32767,8192,true);
    CHECK((key & 32767u) == 32767u);
    CHECK((key >> 16u) == 8192u);
    CHECK((key ^ ReceiverIdentity(32767,8192,false)) == 32768u);
    CHECK(ReceiverHasEmission(key));
    CHECK(!ReceiverHasEmission(ReceiverIdentity(32767,65535,false)));
    CHECK(ReceiverHasEmission(ReceiverIdentity(0,0,true)));
    CHECK(SameReceiverMaterial(key,key));
    CHECK(!SameReceiverMaterial(key,ReceiverIdentity(32766,8192,true)));
    CHECK(!SameReceiverMaterial(key,ReceiverIdentity(32767,8192,false)));
    CHECK(SameReceiverMaterial(ReceiverIdentity(3,19,false),ReceiverIdentity(4,19,false)));
    CHECK(!SameReceiverMaterial(ReceiverIdentity(3,0,false),ReceiverIdentity(4,0,false)));
    CHECK(!SameReceiverMaterial(ReceiverIdentity(3,18,false),ReceiverIdentity(4,19,false)));
    const unsigned finish = ReceiverFinish(0xa58f,23,11,45);
    CHECK((finish & 65535u) == 0xa58fu);
    CHECK(((finish >> 16u) & 31u) == 23u);
    CHECK(((finish >> 21u) & 31u) == 11u);
    CHECK((finish >> 26u) == 45u);
    CHECK(ReceiverDiffuseWeight(0.5f,1.f,0.04f) == 0.f);
    CHECK(ReceiverDiffuseWeight(1.f,0.f,0.04f) == 1.f);
    CHECK(ReceiverDiffuseWeight(0.f,0.f,0.5f) == 0.5f);
}

TEST(scene_ambient_and_local_visibility_keep_channels_and_frames_separate)
{
    using namespace DxrReflections;
    const auto count = ReceiverCells(1025,513);
    CHECK(VisibilityOffset(count,0) == 2u*count);
    CHECK(VisibilityOffset(count,1) == 3u*count);
    CHECK(VisibilityOffset(count,2) == VisibilityOffset(count,0));
    CHECK(VisibilityOffset(count,1) + count - 1u < 4u*count);
    CHECK(BlockedChannel(0.f,0.f) == 0.f);
    CHECK(BlockedChannel(-0.2f,2.f) == 0.f);
    CHECK(BlockedChannel(2.f,2.f) == 1.f);
    CHECK(BlockedChannel(0.5f,2.f) == 0.25f);
    CHECK(BlockedChannel(0.f,2.f) == 0.f);
}

TEST(scene_ambient_visibility_accounts_for_host_contacts_once)
{
    using namespace DxrReflections;
    CHECK(ResidualOcclusion(0.f,0.f,1.f) == 0.f);
    CHECK(ResidualOcclusion(0.25f,0.25f,1.f) == 0.25f);
    CHECK(ResidualOcclusion(0.f,0.25f,1.f) == 0.25f);
    CHECK(ResidualOcclusion(0.25f,0.f,0.75f) == 0.f);
    CHECK(ResidualOcclusion(0.25f,0.f,0.f) == 0.f);
    CHECK(std::abs(0.75f*(1.f-ResidualOcclusion(0.4f,0.2f,0.75f))-0.6f) < 1e-6f);
    CHECK(AmbientBounceLoss(0.f,1.f) == 0.f);
    CHECK(AmbientBounceLoss(0.35f,0.95f) < AmbientBounceLoss(0.35f,0.05f));
    for (int i = 0; i <= 100; ++i)
    {
        float loss = float(i)/100.f;
        for (float albedo : {0.f,0.5f,1.f})
        {
            float corrected = AmbientBounceLoss(loss,albedo);
            CHECK(corrected >= 0.f && corrected <= loss);
        }
    }
}

TEST(contact_horizon_preserves_both_sides_of_the_cosine_integral)
{
    using DxrReflections::ContactSliceLoss;
    for (float facing : {0.03125f,0.2f,0.5f,0.75f,1.f})
        for (float side : {-0.99f,-0.5f,-0.01f,0.f,0.01f,0.5f,0.99f})
        {
            const float length = std::sqrt(facing*facing + side*side);
            if (length > 1.f) continue;
            const float s = side / length;
            CHECK(ContactSliceLoss(-s,s,facing,side,s) == 0.f);
            const auto reference = [&](double h, double sign) {
                if (h <= -sign*s) return 0.0;
                const double arc = std::acos(-sign*s) - std::acos(h);
                return (std::max)(0.0,0.5 * (facing*h*h + sign*side*(arc + h*std::sqrt(1.0-h*h))));
            };
            for (float left : {-s,0.f,0.35f,0.875f,1.f})
                for (float right : {s,0.f,0.6f,1.f})
                {
                    const float loss = ContactSliceLoss(left,right,facing,side,s);
                    CHECK(std::abs(loss - reference(left,1.0) - reference(right,-1.0)) < 1e-6);
                    CHECK(std::abs(loss - ContactSliceLoss(right,left,facing,-side,-s)) < 1e-6f);
                }
        }
}

TEST(ambient_visibility_only_culls_rays_that_cannot_change_the_residual)
{
    using namespace DxrReflections;
    CHECK(!NeedsDiffuseRay(0.f,1.f,1.f));
    CHECK(!NeedsDiffuseRay(AmbientRayReach,0.5f,1.f));
    CHECK(NeedsDiffuseRay(AmbientRayReach,0.6f,1.f));
    CHECK(!NeedsDiffuseRay(AmbientRayReach,0.6f,0.f));
    CHECK(NeedsDiffuseRay(AmbientRayReach,1.f,0.f));
    CHECK(NeedsDiffuseRay(DiffuseReach(true,true,false,false),0.f,0.f));
    CHECK(NeedsDiffuseRay(DiffuseReach(true,false,true,true),0.f,0.f));
    for (unsigned v = 0; v <= 255; ++v)
        for (float fade : {0.f,0.25f,0.5f,0.75f,1.f})
        {
            const float visibility = float(v) / 255.f;
            const float limit = AmbientRayLoss + AmbientContactLoss * fade;
            CHECK(NeedsDiffuseRay(AmbientRayReach,visibility,fade) ==
                (ResidualOcclusion(limit,0.f,visibility) > 0.f));
            for (float loss : {0.f,0.1f,0.35f,limit})
            {
                const float horizon = AmbientRayLoss * fade;
                CHECK(ResidualOcclusion(loss,horizon,visibility) ==
                    ResidualOcclusion(loss,loss >= horizon ? 0.f : horizon,visibility));
            }
        }
}

TEST(scene_diffuse_ray_reach_excludes_empty_emitters_and_preserves_edited_lights)
{
    using DxrReflections::DiffuseReach;
    using DxrReflections::EmissiveReceiver;
    for (unsigned mask = 0; mask < 16; ++mask)
    {
        const bool ao = (mask & 1u) != 0;
        const bool gi = (mask & 2u) != 0;
        const bool emissive = (mask & 4u) != 0;
        const bool meshes = (mask & 8u) != 0;
        const float reach = DiffuseReach(ao,gi,emissive,meshes);
        CHECK(reach == ((gi || (mask & 12u) == 12u) ? 16.f : ao ? 1.8f : 0.f));
        CHECK(EmissiveReceiver(emissive,meshes,0u) == ((mask & 12u) == 12u));
        CHECK(EmissiveReceiver(emissive,meshes,1u) == emissive);
    }
}

TEST(scene_distant_shadow_and_material_queries_choose_complementary_lods)
{
    using DxrReflections::KeepLodSample;
    CHECK(KeepLodSample(0u,254u));
    CHECK(KeepLodSample(RS::SurfaceFlags::LodParent,0u));
    for (unsigned coverage = 0; coverage <= 255; ++coverage)
    {
        const auto child = RS::SurfaceFlags::LodTransition | (coverage << 16u) | 0x83000000u;
        const auto parent = child | RS::SurfaceFlags::LodParent;
        unsigned accepted = 0;
        for (unsigned draw = 0; draw < 255; ++draw)
        {
            CHECK(KeepLodSample(child,draw) != KeepLodSample(parent,draw));
            accepted += KeepLodSample(child,draw);
        }
        CHECK(accepted == coverage);
    }
}

TEST(scene_cutout_mips_keep_close_details_and_limit_minification)
{
    using DxrReflections::CutoutLod;
    CHECK(CutoutLod(0.f) == 0.f);
    CHECK(CutoutLod(0.5f) == 0.f);
    CHECK(CutoutLod(1.5f) == 1.f);
    CHECK(CutoutLod(2.5f) == 2.f);
    CHECK(CutoutLod(12.f) == 2.f);
    CHECK(CutoutLod(std::numeric_limits<float>::quiet_NaN()) == 0.f);
}

TEST(scene_shadow_hints_stay_inside_the_current_ray_segment)
{
    using namespace DxrReflections;
    CHECK(!InsideShadowSegment(0.054f,0.001f,2.f));
    CHECK(InsideShadowSegment(0.056f,ShadowRayMin,2.f));
    CHECK(!InsideShadowSegment(0.08f,0.1f,2.f));
    CHECK(!InsideShadowSegment(0.114f,0.1f,2.f));
    CHECK(InsideShadowSegment(0.116f,0.1f,2.f));
    CHECK(!InsideShadowSegment(1.99f,0.1f,2.f));
    CHECK(!InsideShadowSegment(0.06f,ShadowRayMin,0.07f));
    CHECK(!InsideShadowSegment(std::numeric_limits<float>::quiet_NaN(),ShadowRayMin,2.f));
}

TEST(scene_shadow_hints_retain_all_faces_and_independent_sun_key)
{
    using namespace DxrReflections;
    constexpr unsigned keys[]{0,1,65535,65536,65537,131071,131072};
    for (auto sun : keys)
        for (auto first : keys)
            for (auto second : keys)
            {
                const auto low = LocalShadowKeys(first,second);
                const auto high = SunAndLocalHigh(sun,first,second);
                CHECK((high & ShadowKeyMask) == sun);
                CHECK(LocalShadowKey(low,high,0u) == first);
                CHECK(LocalShadowKey(low,high,1u) == second);
                const auto nextSun = UpdateSunKey(high, sun ^ ShadowKeyMask);
                CHECK((nextSun & ShadowKeyMask) == (sun ^ ShadowKeyMask));
                CHECK(LocalShadowKey(low,nextSun,0u) == first);
                CHECK(LocalShadowKey(low,nextSun,1u) == second);
                CHECK(SunAndLocalHigh(nextSun,second,first) == SunAndLocalHigh(sun ^ ShadowKeyMask,second,first));
            }
    CHECK(RS::MaxInstances * 4 <= ShadowKeyMask);
}

TEST(scene_script_display_follows_the_current_named_render_target)
{
    constexpr uint32_t base = 0x10000u, ref = base+16, target = base+64;
    uint32_t data[40]{};
    auto word = [&](uint32_t at) {
        return at >= base && at-base < sizeof(data) ? data[(at-base)/4] : 0u;
    };
    auto named = [](uint32_t address) { return address == 0x40000u; };
    auto resolve = [&] { return GtaIV::ScriptDisplay::Resolve(base,word,named); };
    data[0] = ref;
    data[(ref-base+0x14)/4] = 0x40000u;
    data[(ref-base+0x18)/4] = target;
    data[(target-base+0x30)/4] = 0x40000u;
    auto& texture = data[(target-base+0x34)/4];
    auto& size = data[(target-base+0x3c)/4];
    texture = 0x50000u;
    size = 0x02000200u;
    auto image = resolve();
    CHECK(image.d3d == texture && image.width == 512 && image.height == 512);
    texture = 0x60000u;
    size = 0x00800100u;
    image = resolve();
    CHECK(image.d3d == texture && image.width == 256 && image.height == 128);
    size = 0x04000200u;
    CHECK(!resolve().d3d);
    size = 0x02000200u;
    data[(target-base+0x30)/4] = 0;
    CHECK(!resolve().d3d);
    data[(target-base+0x30)/4] = 0x40000u;
    data[(ref-base+0x14)/4] = 0;
    CHECK(!resolve().d3d);
    data[0] = 0xfffffff0u;
    CHECK(!resolve().d3d);
}

TEST(scene_script_display_even_black_pixels_occlude_the_cracked_backing)
{
    const uint8_t bgra[]{0,0,0,0, 12,25,100,127};
    uint8_t row[9]{};
    row[8] = 42;
    CHECK(RS::DecodeBgra(bgra,8,2,1,2,1,row,true));
    CHECK(!row[0] && !row[1] && !row[2] && row[3] == 255);
    CHECK(row[4] == 100 && row[5] == 25 && row[6] == 12 && row[7] == 255);
    CHECK(row[8] == 42);
}

TEST(scene_bgra_upload_preserves_alpha_pitch_and_nearest_reduction)
{
    const uint8_t bgra[]{
        1,2,3,4, 5,6,7,8, 9,10,11,12, 255,255,255,255,
        13,14,15,16, 17,18,19,20, 21,22,23,24
    };
    uint8_t out[16]{};
    CHECK(RS::DecodeBgra(bgra,16,3,2,2,2,out,false));
    const uint8_t expected[]{3,2,1,4, 7,6,5,8, 15,14,13,16, 19,18,17,20};
    CHECK(!std::memcmp(out,expected,sizeof(out)));
    CHECK(!RS::DecodeBgra(bgra,11,3,2,2,2,out,false));
    CHECK(!RS::DecodeBgra(bgra,16,3,2,0,2,out,false));
    CHECK(!RS::DecodeBgra(bgra,16,3,2,4,1,out,false));
}

TEST(scene_bc1_decode_respects_transparency_partial_blocks_and_padded_rows)
{
    uint8_t src[36]{};
    src[2] = src[3] = 255;
    src[4] = 7; // transparent, white, black, black
    src[29] = 0xf8; // red in the last block, one valid pixel
    uint8_t out[5*5*4]{};
    CHECK(RS::DecodeBc(src,20,5,5,RS::TextureFlags::Bc1,5,5,out,false));
    CHECK(!out[0] && !out[1] && !out[2] && !out[3]);
    CHECK(out[4] == 255 && out[5] == 255 && out[6] == 255 && out[7] == 255);
    CHECK(out[96] == 255 && !out[97] && !out[98] && out[99] == 255);
    CHECK(!RS::DecodeBc(src,15,5,5,RS::TextureFlags::Bc1,5,5,out,false));
    CHECK(!RS::DecodeBc(src,20,5,5,0,5,5,out,false));
}

TEST(scene_bc2_lens_reduction_ignores_rgb_of_transparent_texels)
{
    // One opaque red texel surrounded by transparent blue.
    const uint8_t src[16]{15,0,0,0,0,0,0,0, 0,248,31,0, 84,85,85,85};
    uint8_t out[16]{};
    CHECK(RS::DecodeBc(src,16,4,4,RS::TextureFlags::Bc2,2,2,out,true));
    CHECK(out[0] == 255 && !out[1] && !out[2] && out[3] == 64);
    CHECK(!out[4] && !out[5] && !out[6] && !out[7]);
    CHECK(RS::DecodeBc(src,16,4,4,RS::TextureFlags::Bc2,1,1,out,true));
    CHECK(out[0] == 255 && !out[1] && !out[2] && out[3] == 16);
    CHECK(RS::DecodeBc(src,16,4,4,RS::TextureFlags::Bc2,1,1,out,false));
    CHECK(out[3] == 255);
}

TEST(scene_bc3_decodes_both_alpha_palettes_including_high_index_bits)
{
    uint8_t src[16]{255,0,2,0,0,0,0,224};
    uint8_t out[64]{};
    CHECK(RS::DecodeBc(src,16,4,4,RS::TextureFlags::Bc3,4,4,out,false));
    CHECK(out[3] == 219 && out[7] == 255 && out[63] == 36);
    src[0] = 10;
    src[1] = 110;
    src[2] = 2 | (6 << 3);
    CHECK(RS::DecodeBc(src,16,4,4,RS::TextureFlags::Bc3,4,4,out,false));
    CHECK(out[3] == 30 && out[7] == 0 && out[63] == 255);
}

TEST(scene_script_display_requires_distinct_body_draws_to_detect_damage)
{
    GtaIV::ScriptDisplay::Visibility screen;
    screen.Observe(1,false);
    screen.Observe(2,false);
    CHECK(!screen.Hidden());
    screen.Observe(3,true);
    screen.Observe(3,false);
    screen.Observe(500,false);
    screen.Observe(500,false);
    CHECK(!screen.Hidden());
    screen.Observe(500,true);
    screen.Observe(501,false);
    CHECK(!screen.Hidden());
    screen.Observe(502,false);
    CHECK(screen.Hidden());
    screen.Observe(900,true);
    CHECK(!screen.Hidden());
}

TEST(scene_irradiance_limits_motion_and_keeps_static_changes)
{
    uint32_t coarse[256]{};
    coarse[0]=42;
    RS::IrradianceGrid stationary{}, moving{}, reordered{};
    stationary.Combine(coarse);
    moving.Add(23.f,12.f,37);
    moving.Add(23.f,12.f,59);
    CHECK(moving.Combine(coarse,&stationary)==9u);
    CHECK(moving.cells[2*64+3]!=42u);
    CHECK(moving.cells[2*64+4]!=0u);
    CHECK(moving.cells[2*64]==42u);
    reordered.Add(23.f,12.f,59);
    reordered.Add(23.f,12.f,37);
    CHECK(reordered.Combine(coarse,&moving)==0u);
    RS::IrradianceGrid updated{};
    coarse[0]=11;
    CHECK(updated.Combine(coarse,&stationary)==16u);
}

TEST(scene_irradiance_limits_light_invalidation_to_reachable_tiles)
{
    RS::IrradianceGrid grid{}, reverse{};
    grid.AddLight(5,5,2,7);
    grid.AddLight(387,382,4,11);
    grid.AddLight(-100,0,1,13);
    CHECK(grid.cells[0] && grid.cells[1] && grid.cells[64] && grid.cells[65]);
    CHECK(!grid.cells[2] && !grid.cells[128] && grid.cells[4095]);
    reverse.AddLight(387,382,4,11);
    reverse.AddLight(5,5,2,7);
    uint32_t base[256]{};
    grid.Combine(base);
    CHECK(reverse.Combine(base,&grid)==0);
}

TEST(scene_irradiance_tracks_emitter_frames_next_to_static_lights)
{
    uint32_t coarse[256]{};
    coarse[0]=91;
    RS::IrradianceGrid first{}, changed{}, off{};
    first.AddEmitter(21.f,21.f,2.f,17);
    changed.AddEmitter(21.f,21.f,2.f,19);
    for (auto* grid : {&first,&changed,&off}) grid->AddLight(21.f,21.f,30.f,23);
    first.Combine(coarse);
    // The sign reaches [3,39] on both axes, including the next coarse cell.
    CHECK(changed.Combine(coarse,&first)==49u);
    CHECK(off.Combine(coarse,&changed)==49u);
    CHECK(first.cells[6*64+6]!=changed.cells[6*64+6]);
    CHECK(first.cells[7]==off.cells[7]);
}

TEST(scene_irradiance_caster_covers_long_bounds_and_tracks_pose_changes)
{
    RS::IrradianceGrid rigid{}, skinned{}, edge{};
    rigid.AddCaster(4,13,35,17,13,0);
    skinned.AddCaster(4,13,35,17,13,2);
    // Padded footprint spans columns 0..6 and rows 1..3.
    uint32_t coarse[256]{};
    CHECK(rigid.cells[64]==13 && rigid.cells[3*64+6]==13);
    CHECK(!rigid.cells[2*64+7] && !rigid.cells[4*64]);
    rigid.Combine(coarse);
    CHECK(skinned.Combine(coarse,&rigid)==21u);
    edge.AddCaster(-45,388,-5,390,3,0);
    CHECK(edge.cells[63*64]==3 && !edge.cells[63*64+1]);
}

TEST(scene_irradiance_refreshes_uncovered_tiles_and_preserves_static_neighbours)
{
    RS::IrradianceGrid raw[2]{};
    RS::IrradianceHistory history{};
    const auto initial=history.Update(10,raw,false,0,0).cells[0];
    raw[1].Add(1,1,7);
    const auto& blocked=history.Update(11,raw,true,0,0);
    CHECK(blocked.cells[0]==0u && blocked.cells[2]==initial);
    const auto& exposed=history.Update(12,raw,true,0,0);
    CHECK(exposed.cells[0]==0u);
    CHECK(exposed.cells[2]==initial);
    raw[1]={};
    const auto fresh=history.Update(13,raw,true,0,0).cells[0];
    CHECK(fresh && fresh!=initial);
    CHECK(history.Update(14,raw,true,0,0).cells[0]==fresh);
    CHECK(history.Update(15,raw,false,0,0).cells[2]!=initial);
}

TEST(scene_irradiance_follows_world_tiles_on_camera_grid_shifts)
{
    RS::IrradianceGrid raw[2]{};
    RS::IrradianceHistory history{};
    CHECK(history.Update(0,raw,false,0,0).cells[0]!=0u);
    raw[0].cells[4]=73;
    raw[1].cells[4*64]=73;
    const auto& before=history.Update(2,raw,false,0,0);
    const auto empty=before.cells[0];
    const auto& shifted=history.Update(3,raw,true,24,-24);
    CHECK(shifted.cells[4*64]==before.cells[4]);
    CHECK(shifted.cells[0]!=before.cells[0]);
    CHECK(shifted.cells[4*64+60]!=before.cells[64]);
    CHECK(history.Update(4,raw,true,-24,24).cells[4]==shifted.cells[4*64]);
    CHECK(history.Update(5,raw,true,384,0).cells[0]!=empty);
}

TEST(scene_irradiance_clips_moving_objects_at_grid_edges)
{
    uint32_t coarse[256]{};
    RS::IrradianceGrid empty{}, grid{};
    grid.Add(-0.5f,-1.f,1);
    grid.Add(384.f,384.f,2);
    grid.Add(-7.f,20.f,4);
    grid.Add(1.e20f,20.f,8);
    CHECK(grid.Combine(coarse,&empty)==2u);
    CHECK(grid.cells[0]!=0u);
    CHECK(grid.cells[4095]!=0u);
}

namespace
{
    struct ScanPool
    {
        int data[19]{};
        uint8_t flags[19]{};
        int* m_aStorage = data;
        uint8_t* m_aFlags = flags;
        int32_t m_nSize = 19, m_nStorageSize = sizeof(int);
        int* GetSlot(int32_t i) { return (m_aFlags[i] & 0x80) ? nullptr : m_aStorage + i; }
    };
}

TEST(scene_pool_handles_require_an_occupied_slot_of_the_same_generation)
{
    using GtaIV::LivePoolEntity;
    ScanPool pool{};
    const int32_t handle = (18 << 8) | 7;
    pool.flags[18] = 7;
    CHECK(LivePoolEntity(&pool,handle) == reinterpret_cast<uintptr_t>(&pool.data[18]));
    CHECK(LivePoolEntity(&pool,-1) == 0);
    CHECK(LivePoolEntity(&pool,19 << 8) == 0);
    pool.flags[18] = 0x87;
    CHECK(LivePoolEntity(&pool,handle) == 0);
    CHECK(LivePoolEntity(&pool,handle | 0x80) == 0);
    pool.flags[18] = 8;
    CHECK(LivePoolEntity(&pool,handle) == 0);
    CHECK(LivePoolEntity(&pool,handle+1) == reinterpret_cast<uintptr_t>(&pool.data[18]));
    pool.m_aFlags = nullptr;
    CHECK(LivePoolEntity(&pool,handle+1) == 0);
}

TEST(scene_lod_warmup_bounds_work_and_discards_the_old_view)
{
    GtaIV::LodWarmup queue;
    for (uint16_t i = 0; i < 53; ++i) queue.Enqueue(i);
    unsigned expected = 0;
    queue.Advance([&](uint16_t model) { CHECK(model == expected++); return true; });
    CHECK(expected == 48);
    queue.Advance([&](uint16_t model) { CHECK(model == 48); return false; });
    CHECK(queue.cursor == 49);
    queue.Begin();
    queue.Advance([](uint16_t) { CHECK(false); return false; });
    CHECK(queue.cursor == 0 && queue.models.empty());
}

TEST(scene_lod_warmup_interleaves_approaching_models_and_preserves_partial_slices)
{
    GtaIV::LodWarmup queue;
    for (uint16_t i = 0; i < 6; ++i) queue.Enqueue(i);
    queue.Enqueue(2,true);
    queue.Enqueue(65535,true);
    queue.Enqueue(65535,true);
    queue.Enqueue(7,true);
    constexpr uint16_t expected[]{0,1,2,65535,3,4,5,7};
    unsigned n = 0;
    for (unsigned i = 0; i < 8; ++i)
        queue.Advance([&](uint16_t id) { CHECK(id == expected[n++]); return false; });
    CHECK(n == 8 && !queue.Pending());
    queue.Enqueue(2,true);
    CHECK(!queue.Pending());
    queue.Begin();
    for (uint16_t i = 0; i < 100; ++i) queue.Enqueue(i,true);
    CHECK(queue.approaching.size() == 96);
    queue.Advance([](uint16_t) { return true; });
    CHECK(queue.incoming == 48 && queue.Pending());
    queue.Begin();
    CHECK(!queue.Pending());
}

TEST(scene_staged_pool_scan_survives_a_driving_refresh_but_not_a_camera_jump)
{
    using Scan = GtaIV::StaticPoolScan;
    CHECK(!Scan::RefreshDue(300,12.f*12.f));
    CHECK(Scan::RefreshDue(300,13.f*13.f));
    CHECK(Scan::CanConsume(300,13.f*13.f));
    CHECK(Scan::CanConsume(300,18.f*18.f));
    CHECK(!Scan::CanConsume(300,19.f*19.f));
    CHECK(Scan::RefreshDue(500,0.f));
    CHECK(!Scan::CanConsume(601,0.f));
    CHECK(Scan::StartMs + Scan::Slices * 25 <= Scan::RefreshMs);
}

TEST(scene_staged_pool_scan_rechecks_recycled_slots_and_unfinished_tail)
{
    ScanPool pool;
    GtaIV::StaticPoolScan scan;
    pool.flags[1] = 0x80;
    auto distant = [](uintptr_t) { return true; };
    for (int i=0; i<3; ++i) scan.Advance(&pool,distant); // slots 0..5
    pool.flags[0] = 1;    // replacement
    pool.flags[1] = 2;    // new occupant
    pool.flags[4] = 0x80; // removed
    std::vector<int> visited;
    auto visit = [&](uintptr_t entity) { visited.push_back(int(reinterpret_cast<int*>(entity) - pool.data)); };
    CHECK(scan.Consume(&pool,visit));
    CHECK(visited.size() == 15);
    CHECK(visited.size() >= 3 && visited[0] == 0 && visited[1] == 1 && visited[2] == 6);
    CHECK(!visited.empty() && visited.back() == 18);
    visited.clear();
    CHECK(scan.Consume(&pool,visit));
    CHECK(visited.size() == 18);
}

TEST(scene_staged_pool_scan_preserves_order_and_invalidates_changed_layout)
{
    ScanPool pool;
    GtaIV::StaticPoolScan scan;
    unsigned tested = 0;
    auto distant = [&](uintptr_t entity)
    {
        ++tested;
        return (reinterpret_cast<int*>(entity) - pool.data) % 2 == 0;
    };
    for (int i = 0; i < scan.Slices; ++i) scan.Advance(&pool,distant);
    CHECK(tested == 19);
    unsigned count = 0;
    const bool consumed = scan.Consume(&pool,[&](uintptr_t entity)
    {
        CHECK(reinterpret_cast<int*>(entity) - pool.data == 2 * int(count) + 1);
        ++count;
    });
    CHECK(consumed && count == 9);
    auto visit = [&](uintptr_t) { ++count; };
    scan.Advance(&pool,distant);
    ScanPool replacement;
    count = 0;
    CHECK(scan.Consume(&replacement,visit));
    CHECK(count == 19);
    scan.Advance(&pool,distant);
    scan.Discard();
    count = 0;
    CHECK(scan.Consume(&pool,visit));
    CHECK(count == 19);
    scan.Advance(&pool,distant);
    CHECK(!scan.Consume(static_cast<ScanPool*>(nullptr),visit));
}

TEST(scene_motion_reuses_only_uploaded_palettes_in_shared_slot_order)
{
    RS::PublishedPoses<uint32_t> poses;
    using Palette = std::vector<uint32_t>;
    const auto a = std::make_shared<const Palette>(Palette{1,2,3});
    const auto same = std::make_shared<const Palette>(*a);
    const auto b = std::make_shared<const Palette>(Palette{1,2,4});
    poses.Reset(2);
    poses.Record(1,42,a);
    CHECK(poses.Matches(1,42,same));
    CHECK(!poses.Matches(0,42,a));
    CHECK(!poses.Matches(1,43,a));
    CHECK(!poses.Matches(1,42,std::make_shared<const Palette>(Palette{1,2})));
    CHECK(!poses.Matches(1,42,{}));
    // A cadence skip leaves the first upload in place.
    CHECK(!poses.Matches(1,42,b));
    CHECK(poses.Matches(1,42,a));
    poses.Record(1,42,b);
    poses.Record(0,43,a);
    CHECK(poses.Matches(1,42,b) && poses.Matches(0,43,same));
    RS::PublishedPoses<uint32_t> next;
    next.Reset(3);
    next.Carry(2,poses,1,42);
    next.Carry(0,poses,1,43);
    next.Carry(1,poses,UINT32_MAX,42);
    CHECK(next.Matches(2,42,b) && !next.Matches(0,43,b) && !next.Matches(1,42,b));
    CHECK(!poses.Matches(1,42,a));
    poses.Reset(2);
    CHECK(!poses.Matches(1,42,b));
    poses.Reset(0);
    CHECK(!poses.Matches(0,43,a));
}

TEST(scene_pose_comparison_reuses_only_an_identical_pair_of_rigs)
{
    using Poses = RS::PublishedPoses<uint32_t>;
    using Palette = std::vector<uint32_t>;
    const auto original = std::make_shared<const Palette>(Palette{1,2,3});
    const auto same = std::make_shared<const Palette>(*original);
    const auto moved = std::make_shared<const Palette>(Palette{1,2,4});
    Poses poses;
    Poses::Comparison equal;
    poses.Reset(3);
    poses.Record(0,40,original);
    poses.Record(1,41,original);
    poses.Record(2,42,moved);
    CHECK(poses.Matches(0,40,same,&equal));
    CHECK(equal.uploaded == original && equal.current == same);
    CHECK(poses.Matches(1,41,same,&equal));
    CHECK(!poses.Matches(1,40,same,&equal));
    CHECK(!poses.Matches(1,41,moved,&equal));
    CHECK(!poses.Matches(2,42,same,&equal));
    poses.Record(1,41,moved);
    CHECK(!poses.Matches(1,41,same,&equal));
    poses.Reset(3);
    CHECK(!poses.Matches(0,40,same,&equal));
}

TEST(scene_filtered_snapshot_checks_order_additions_and_removals)
{
    using View = RS::FilteredInstances<int>;
    auto keep = [](int v) { return v > 0; };
    auto visible = [&](std::vector<int> rows) { return View(std::make_shared<const std::vector<int>>(std::move(rows)),keep); };
    const auto previous = visible({1,2});
    CHECK(previous.Matches(visible({0,1,-1,2,0})));
    CHECK(!previous.Matches(visible({1,2,3})));
    CHECK(!previous.Matches(visible({1,-2})));
    CHECK(!previous.Matches(visible({2,1})));
    CHECK(visible({}).Matches(visible({0,-1})));
}

TEST(scene_visible_rows_share_geometry_without_reassigning_cached_materials)
{
    using View = RS::FilteredInstances<int>;
    auto data = std::make_shared<const std::vector<int>>(std::vector<int>{7,8,9});
    const View before(data,[](int v) { return v != 9; });
    const View after(data,[](int v) { return v != 7; });
    CHECK(!before.Matches(after));
    CHECK(before.Matches(View(data,[](int v) { return v != 9; })));
    CHECK(before.rows[1] == after.rows[0]);
    CHECK(&before[1] == &after[0]);
    CHECK(before[0] == 7 && after[1] == 9);
}

TEST(scene_window_area_lights_follow_the_current_emission_draw)
{
    using namespace RS::EmissionControl;
    RS::Instance item{};
    RS::EmissiveDraw draws[RS::MaxEmissiveDraws]{};
    CHECK(!WindowDraw(item,draws));
    item.MaterialSlots = (RS::MaxEmissiveDraws << 16) | 3u;
    CHECK(!WindowDraw(item,draws));
    auto& draw = draws[RS::MaxEmissiveDraws-1];
    draw = {{1.f,0.f,0.f},0.f,{0.f,1.f,0.f},2.f};
    CHECK(WindowDraw(item,draws) == &draw);
    CHECK(draw.Strength == 0.f);
    RS::WindowEmitter pane{};
    pane.CornerUV = RS::PackHalf2(0.f,0.f);
    pane.AcrossUV = RS::PackHalf2(1.f,0.f);
    pane.VerticalUV = RS::PackHalf2(0.f,1.f);
    TransformWindowUVs(pane,draw);
    CHECK(pane.AcrossUV == RS::PackHalf2(1.f,0.f));
    // Rotation and scrolling across a wrap must preserve the whole span.
    draw = {{0.f,-1.f,2048.25f},3.f,{2.f,0.f,-1024.125f},1.f};
    TransformWindowUVs(pane,draw);
    CHECK(pane.CornerUV == RS::PackHalf2(0.25f,-0.125f));
    CHECK(pane.AcrossUV == RS::PackHalf2(0.25f,1.875f));
    CHECK(pane.VerticalUV == RS::PackHalf2(-0.75f,-0.125f));
    item.MaterialSlots = (RS::MaxEmissiveDraws+1u) << 16;
    CHECK(!WindowDraw(item,draws));
}

TEST(scene_window_textures_follow_visible_placements_of_the_same_mesh)
{
    RS::Instance packet[4]{};
    RS::PublishedTextureRows rows;
    for (unsigned i = 1; i < 4; ++i)
    {
        packet[i].Id = 42;
        packet[i].DiffuseTextureSlot = 100+i;
        rows.Record(2*i,i);
    }
    // Admission can pin a replacement after its texture was recorded.
    packet[2].SetResidencyOnly();
    size_t cursor = 0;
    CHECK(!rows.Find(0,packet,cursor));
    CHECK(rows.Find(2,packet,cursor) == &packet[1]);
    CHECK(rows.Find(2,packet,cursor) == &packet[1]); // second pane on that instance
    CHECK(!rows.Find(3,packet,cursor));             // filtered or deferred
    CHECK(!rows.Find(4,packet,cursor));
    CHECK(rows.Find(6,packet,cursor) == &packet[3]);
    CHECK(!rows.Find(7,packet,cursor));
    // A motion-only frame may skip every earlier row.
    cursor = 0;
    CHECK(rows.Find(6,packet,cursor) == &packet[3]);
    rows.Clear();
    cursor = 0;
    CHECK(rows.Empty() && !rows.Find(2,packet,cursor));
    rows.Record(4,1);
    CHECK(rows.Find(4,packet,cursor) == &packet[1]);
    packet[1].DiffuseTextureSlot = 0;
    CHECK(!rows.Find(4,packet,cursor));
}

TEST(scene_mesh_cost_rows_follow_reorders_feedback_and_eviction)
{
    RS::MeshCosts<unsigned> costs;
    costs.SetWorldSize(2);
    costs.World(0,42) = 17;
    CHECK(costs.World(1,42) == 17);
    for (unsigned i=100; i<5000; ++i) costs[i] = i;
    costs[42] = 23;
    CHECK(costs.World(0,42) == 23);
    CHECK(costs.World(0,150) == 150);
    costs.SetWorldSize(1);
    costs.Sweep([](unsigned cost) { return cost == 150; });
    CHECK(!costs.Find(150));
    costs.SetWorldSize(2);
    CHECK(costs.World(0,150) == 0);
    CHECK(costs.World(1,42) == 23);
    costs.Clear();
    costs.SetWorldSize(1);
    CHECK(costs.World(0,42) == 0);
}

TEST(scene_building_swaps_refresh_on_replacement_and_reversal)
{
    GtaIV::BuildingSwaps swaps;
    GtaIV::BuildingSwaps::Table table{};
    const auto parent=[](uint32_t id) { return id==10 ? 20u : 0u; };
    const auto original=swaps.Placement(20);
    const auto unrelated=swaps.Placement(30);
    table[0]={0,~0u,~0u};
    CHECK(!swaps.Update(table,parent));
    table[0]={10,19514,19515};
    CHECK(swaps.Update(table,parent));
    const auto burnt=swaps.Placement(20);
    CHECK(burnt!=original && swaps.Placement(30)==unrelated);
    CHECK(!swaps.Update(table,parent) && swaps.Placement(20)==burnt);
    table[1]={20,20934,20935};
    CHECK(swaps.Update(table,parent));
    const auto both=swaps.Placement(20);
    table[0].active=100;
    CHECK(swaps.Update(table,parent) && swaps.Placement(20)!=both);
    CHECK(swaps.Update({},parent));
    CHECK(swaps.Placement(20)==original && swaps.Placement(30)==unrelated);
}

TEST(scene_closed_room_requires_all_exits_hidden_behind_the_first_door)
{
    namespace IV=GtaIV::InteriorVisibility;
    // Apartment, stairs, limbo. The stairwell exit is one floor lower.
    const IV::Point eye{888.831f,-500.35f,20.493f};
    const IV::Quad door{{{891.71f,-501.57f,18.3f},{891.71f,-501.57f,21.f},
                         {893.41f,-501.57f,21.f},{893.41f,-501.57f,18.3f}}};
    const IV::Quad outside{{{896.03f,-504.14f,14.03f},{896.03f,-504.14f,16.73f},
                            {896.03f,-505.84f,16.73f},{896.03f,-505.84f,14.03f}}};
    IV::Portal portals[]={{2,1,door},{2,0,outside}};
    CHECK(IV::Enclosed(eye,1,3,portals));
    CHECK(IV::Enclosed({893.263f,-497.121f,20.388f},1,3,portals));
    // The camera near the stairs sees the doorway chain in projection
    // only when looking back. Restore exterior geometry before the edge.
    const IV::Point nearStairs{890.036f,-500.406f,20.169f};
    const IV::Plane away[] = {{{0,1,0},500.406f}};
    const IV::Plane edge[] = {{{0,1,0},501.1f}};
    const IV::Plane toward[] = {{{0,-1,0},-500.406f}};
    CHECK(!IV::Enclosed(nearStairs,1,3,portals));
    CHECK(IV::Enclosed(nearStairs,1,3,portals,away));
    CHECK(!IV::Enclosed(nearStairs,1,3,portals,edge));
    CHECK(IV::Enclosed(nearStairs,1,3,portals,edge,true));
    CHECK(!IV::Enclosed(nearStairs,1,3,portals,toward,true));
    CHECK(!IV::Enclosed(nearStairs,2,3,portals,away));
    CHECK(!IV::Enclosed(eye,2,3,portals));
    CHECK(!IV::Enclosed(eye,0,3,portals));
    CHECK(!IV::Enclosed(eye,1,3,{}));
    CHECK(!IV::Enclosed(eye,1,3,{portals,1}));
    portals[1].corners={};
    CHECK(!IV::Enclosed(eye,1,3,portals));
    portals[1]={2,3,outside};
    CHECK(!IV::Enclosed(eye,1,3,portals));
    portals[1]={2,0,door};
    for (auto& p:portals[1].corners)
        p={2*p.x-eye.x,2*p.y-eye.y,2*p.z-eye.z};
    CHECK(!IV::Enclosed(eye,1,3,portals));
    IV::Portal multiple[]={{1,2,door},{0,2,outside},portals[1]};
    CHECK(!IV::Enclosed(eye,1,3,multiple));
}

TEST(scene_mirror_visibility_matches_covered_tiles_for_native_color_copies)
{
    const float eye[3]{1000.f,80.f,10.f};
    const float clip[4][4]{{1,0,0,0},{0,0,1,0},{},{0,1,0,0}};
    float m[3][4]{{0.1f,0,0,1000},{0,0,-1,81},{0,0.04f,0,10}};
    const auto check = [&](bool visible)
    {
        RS::ReflectorTiles tiles{};
        CHECK(RS::ProjectReflector(m,eye,clip) == visible);
        CHECK(RS::ProjectReflector(m,eye,clip,&tiles) == visible);
        CHECK(std::any_of(tiles.begin(),tiles.end(),[](uint32_t mask) { return mask != 0; }) == visible);
    };
    check(true);
    for (int axis : {0,2})
    {
        for (float sign : {-1.f,1.f})
        {
            m[axis][3] = eye[axis]+sign;
            check(true);
            m[axis][3] = eye[axis]+sign*2.f;
            check(false);
        }
        m[axis][3] = eye[axis];
    }
    m[1][2] = 1.f;
    check(false); // back face
    m[1][3] = 79.f;
    check(false); // behind the eye
    m[1][2] = -1.f;
    m[1][3] = 80.05f;
    m[1][0] = 0.1f;
    check(true); // two corners behind the eye
}

TEST(scene_driver_mirror_aims_from_the_rendered_eye_without_moving_the_outline)
{
    const float target[3]{0.f,-1.f,0.f};
    for (float translation : {0.f, 1000.f, -1500.f})
        for (float lateral : {-0.75f,0.f,0.5f})
        {
            float m[3][4]{{0.1f,0.f,0.f,translation},{0.f,0.f,-1.f,80.f},{0.f,0.04f,0.f,10.f}};
            const float eye[3]{translation+lateral,79.f,10.25f};
            RS::AimInset(eye,target,m);
            CHECK(m[0][0] == 0.1f && m[2][1] == 0.04f);
            CHECK(m[0][3] == translation && m[1][3] == 80.f && m[2][3] == 10.f);
            const float length = std::sqrt(lateral*lateral+1.f+0.25f*0.25f);
            float dot = 0.f;
            for (int j = 0; j < 3; ++j) dot += (m[j][3]-eye[j])*m[j][2]/length;
            for (int j = 0; j < 3; ++j)
            {
                const float reflected = (m[j][3]-eye[j])/length - 2.f*dot*m[j][2];
                CHECK(std::abs(reflected-target[j]) < 1e-5f);
            }
        }
}

TEST(scene_driver_mirror_keeps_physical_normal_for_invalid_aim)
{
    const float centre[3]{}, target[3]{0.f,-1.f,0.f}, opposite[3]{0.f,1.f,0.f};
    const float invalid[3]{std::numeric_limits<float>::quiet_NaN(),0.f,0.f};
    float normal[3]{0.f,-1.f,0.f};
    for (const auto* eye : {centre,opposite,invalid})
    {
        RS::AimReflector(eye,centre,target,normal);
        CHECK(normal[0] == 0.f && normal[1] == -1.f && normal[2] == 0.f);
    }
}

TEST(scene_reflector_optics_keep_flat_defaults_and_pack_clearance)
{
    CHECK(RS::PackReflectorOptics(1.f,0.f) == 0xd1000400u);
    CHECK(RS::PackReflectorOptics(1.5f,0.025f) == 0xd1190600u);
    CHECK(!RS::PackReflectorOptics(0.f,0.f));
    CHECK(!RS::PackReflectorOptics(1.f,0.256f));
}

TEST(scene_inset_haze_preserves_nearby_detail_and_meets_the_sky_at_any_range)
{
    using DxrReflections::InsetVisibility;
    for (float limit : {25.f, 100.f, 200.f})
    {
        CHECK(InsetVisibility(0.60f*limit,limit,1.f,false) == 1.f);
        CHECK(InsetVisibility(0.75f*limit,limit,1.f,true) == 1.f);
        CHECK(InsetVisibility(0.85f*limit,limit,0.f,false) < InsetVisibility(0.85f*limit,limit,0.f,true));
        CHECK(InsetVisibility(0.85f*limit,limit,1.f,true) < InsetVisibility(0.85f*limit,limit,0.f,true));
        for (bool emitter : {false,true})
        {
            float previous = 1.f;
            for (int step=0; step<=101; ++step)
            {
                float v = InsetVisibility(limit*float(step)/100.f,limit,0.35f,emitter);
                CHECK(v >= 0.f && v <= previous);
                if (step >= 100) CHECK(v == 0.f);
                previous = v;
            }
        }
    }
}

TEST(plate_capture_checks_the_active_material_independently_of_geometry)
{
    const GtaIV::PlateBinding plate{10,20,30,40};
    CHECK(plate.Matches(10,30,40,20,21));
    CHECK(plate.Matches(10,30,40,21,20));
    // A replacement atlas still uses the two backing maps.
    CHECK(plate.Matches(10,40,30,51,52));
    CHECK(!plate.Matches(10,30,40,0,0));
    CHECK(!plate.Matches(10,30,40,51,51));
    CHECK(!plate.Matches(10,1,2,51,52));
    CHECK(plate.Matches(11,30,40,20,21));
    CHECK(!plate.Matches(11,30,40,51,52));
    CHECK(!plate.Matches(11,1,2,20,21));
    CHECK(!GtaIV::PlateBinding{}.Matches(0,0,0,0,0));
}

TEST(scene_instance_visibility_and_colour_options_are_independent)
{
    RS::Instance item{};
    item.AlbedoRgb8 = 0x007fa5bcu;
    CHECK(item.CameraVisible() && !item.EmitterCover() && !item.PlanarReflector() && !item.VertexTint());
    item.SetCameraVisible(false);
    item.SetEmitterCover(true);
    item.SetVertexTint(true);
    item.SetPlanarReflector(true);
    item.SetCameraAlbedo(true);
    CHECK(item.CameraAlbedo() && !item.CameraVisible() && item.EmitterCover() && item.PlanarReflector() && item.VertexTint());
    item.SetPlanarReflector(false);
    item.SetEmitterCover(false);
    CHECK(!item.CameraVisible() && !item.EmitterCover() && !item.PlanarReflector() && item.VertexTint());
    item.SetCameraVisible(true);
    item.SetVertexTint(false);
    CHECK(item.CameraAlbedo());
    item.SetCameraAlbedo(false);
    CHECK(item.AlbedoRgb8 == 0x007fa5bcu);
}

namespace Decal
{
    using uint = uint32_t;
    #include "helper/dxrdecal.hlsli"
}

TEST(scene_masked_decals_respect_receiver_depth_and_texture_channels)
{
    // Behind the poster and rug, respectively. Leave the existing search
    // band intact for ordinary projected markings.
    CHECK(!Decal::AcceptDecalDepth(true,5.00855f,5.01686f));
    CHECK(!Decal::AcceptDecalDepth(true,5.35639f,5.38036f));
    CHECK(Decal::AcceptDecalDepth(false,5.35639f,5.38036f));
    CHECK(Decal::AcceptDecalDepth(true,5.03f,5.01686f));
    CHECK(Decal::AcceptDecalDepth(true,5.f,5.0001f));
    const auto green = RS::PackLayerMask(0.f,1.f,0.f);
    CHECK(Decal::DecalMaskCoverage(green,1.f,0.f,1.f,1.f) == 0.f);
    CHECK(std::abs(Decal::DecalMaskCoverage(green,0.f,0.5f,0.f,0.25f)-0.125f) < 1e-5f);
    CHECK(Decal::DecalMaskCoverage(0u,1.f,1.f,1.f,1.f) == 0.f);
    const auto mixed = RS::PackLayerMask(0.5f,0.f,2.f);
    CHECK(std::abs(Decal::DecalMaskCoverage(mixed,0.5f,0.f,0.25f,1.f)-0.75f) < 0.003f);
}

TEST(scene_specular_weights_keep_gloss_and_scale_only_the_rgb_mask)
{
    const auto normal = RS::SpecularWeights::Pack(1.f,0.f,0.5f);
    CHECK(normal.exponent == 0 && normal.rgb == 0x8000ffu);
    const auto weights = RS::SpecularWeights::Pack(0.f,1.2f,0.f);
    CHECK(weights.exponent == 1 && weights.rgb == 0x009900u);
    const auto mixed = RS::SpecularWeights::Pack(0.5f,2.25f,1.f);
    CHECK(mixed.exponent == 2 && mixed.rgb == 0x408f20u);
    const auto limit = RS::SpecularWeights::Pack(0.f,0.f,12.f);
    CHECK(limit.exponent == 3 && limit.rgb == 0xff0000u);

    RS::Instance item{};
    item.AlbedoRgb8 = 0x123456u;
    item.MaterialSlots = 1u << 16;
    item.Surface = RS::SurfaceFlags::WeightedSpecular | RS::SurfaceFlags::GlossInAlpha;
    item.Tint = (33u << 24) | weights.rgb;
    item.SetCameraVisible(false);
    item.SetSpecularWeightExponent(weights.exponent);
    CHECK(item.SpecularWeightExponent() == 1 && item.Tint == 0x21009900u);
    CHECK(!item.CameraVisible() && (item.AlbedoRgb8 & 0xffffffu) == 0x123456u);
    CHECK(item.SetMaskedFinish(0.5f,0.85f,0.5f,0.32f));
    item.Surface = RS::SurfaceFlags::LodTransition | 0x42800000u;
    CHECK(item.MaskedFinish() && item.SpecularWeightExponent() == 1);
    item.Surface |= RS::SurfaceFlags::Tint;
    CHECK(item.SpecularWeightExponent() == 0);
    item.Surface = RS::SurfaceFlags::PbrMaps | RS::SurfaceFlags::WeightedSpecular;
    CHECK(item.SpecularWeightExponent() == 0);
    item.Surface = RS::SurfaceFlags::WeightedSpecular;
    item.SetSpecularWeightExponent(0);
    CHECK(item.MaskedFinish() && item.SpecularWeightExponent() == 0);
}

TEST(scene_masked_finish_keeps_atlas_weights_across_lod_transitions)
{
    RS::Instance item{};
    item.AlbedoRgb8 = 0x123456u;
    item.Surface = RS::SurfaceFlags::WeightedSpecular | RS::SurfaceFlags::GlossInAlpha;
    item.Tint = 0x3800ff00u;
    CHECK(!item.SetMaskedFinish(0.5f,0.85f,0.5f,0.32f));
    item.MaterialSlots = (23u << 16) | 7u;
    CHECK(!item.SetMaskedFinish(0.5f,0.501f,0.5f,0.32f));
    CHECK(!item.MaskedFinish() && !item.Reserved);
    CHECK(item.SetMaskedFinish(0.5f,0.85f,0.5f,0.32f));
    CHECK(item.MaskedFinish() && item.Reserved == 0x5280d980u);
    CHECK(item.Tint == 0x3800ff00u && (item.AlbedoRgb8 & 0xffffffu) == 0x123456u);
    item.Surface = RS::SurfaceFlags::LodTransition | 0x42800000u;
    CHECK(item.MaskedFinish());
    item.Surface |= RS::SurfaceFlags::Pbr;
    CHECK(!item.MaskedFinish());
    item.Surface = RS::SurfaceFlags::WeightedSpecular | RS::SurfaceFlags::Tint;
    CHECK(!item.MaskedFinish());
    item.Surface = RS::SurfaceFlags::WeightedSpecular;
    item.Flags = RS::InstanceFlags::Clearcoat;
    CHECK(!item.MaskedFinish());
    item.Flags = 0;
    item.Reserved = 0xffffffffu;
    CHECK(!item.MaskedFinish());
}

TEST(closed_medium_requires_a_dedicated_boundary_and_preserves_visibility)
{
    RS::Instance item{};
    CHECK(!RS::SetClosedMedium(item,1.5f,1u));
    item.Flags = RS::InstanceFlags::ThinGlass;
    item.SetCameraVisible(false);
    CHECK(RS::SetClosedMedium(item,1.333f,255u,0xaabbccu));
    CHECK(!item.CameraVisible() && RS::ClosedMedium(item));
    CHECK(item.Reserved == 0xc1ff0535u && (item.AlbedoRgb8 & 0xffffffu) == 0xaabbccu);
    CHECK(!RS::SetClosedMedium(item,0.99f,1u));
    CHECK(!RS::SetClosedMedium(item,1.33f,256u));
    CHECK(!RS::SetClosedMedium(item,1.33f,1u,0x1000000u));
    CHECK(item.Reserved == 0xc1ff0535u);
    CHECK(RS::SetPaneOptics(item,0.005f,1.5f));
    CHECK(!RS::ClosedMedium(item));
    item.Flags |= RS::InstanceFlags::ThinTransmissive;
    CHECK(!RS::SetClosedMedium(item,1.5f,0u));
}

TEST(scene_material_override_preserves_closed_optics_on_shared_mesh)
{
    auto packet = std::make_unique<RS::Packet>();
    packet->InstanceCount = 2;
    auto& boundary = packet->Instances[0];
    boundary.Id = packet->Instances[1].Id = 42;
    boundary.Flags = RS::InstanceFlags::ThinGlass;
    CHECK(RS::SetClosedMedium(boundary,1.52f,10u));
    RS::MaterialLibrary overrides;
    CHECK(overrides.SetSurface(42,0.2f,0.f,0.04f));
    overrides.Apply(*packet);
    CHECK(RS::ClosedMedium(boundary));
    CHECK(packet->Instances[1].Surface & RS::SurfaceFlags::Pbr);
}

TEST(pane_pigment_preserves_optics_and_excludes_other_materials)
{
    RS::Instance sheet{};
    sheet.Flags = RS::InstanceFlags::ThinGlass;
    CHECK(RS::SetPaneOptics(sheet,0.005f,1.5f));
    const auto clear = sheet.Reserved;
    CHECK((clear >> 28) == 10u);
    CHECK(RS::SetPaneOptics(sheet,0.005f,1.5f,true));
    CHECK((sheet.Reserved >> 28) == 11u);
    CHECK((sheet.Reserved ^ clear) == (1u << 28));
    // An index-matched sheet carries diffuse coverage without a glass interface.
    CHECK(RS::SetPaneOptics(sheet,0.0001f,1.f,true));
    CHECK(sheet.Reserved == 0xb3e80064u);
    CHECK(RS::SetPaneOptics(sheet,0.005f,1.5f));
    CHECK(sheet.Reserved == clear);
    sheet.Flags |= RS::InstanceFlags::Emissive;
    CHECK(!RS::SetPaneOptics(sheet,0.012f,1.4f,true));
    CHECK(sheet.Reserved == clear);
}

TEST(scene_update_requires_acknowledged_membership)
{
    auto packet = std::make_unique<RS::Packet>();
    RS::Writer writer(*packet);
    auto& frame = writer.Begin(1,1);
    CHECK(!writer.BeginUpdate(2));
    frame.NearClip = 0.1f;
    frame.FarClip = 100;
    EffectStudy::Floor(writer);
    EffectStudy::Effects(writer,0);
    frame.Flags |= RS::ReflectionFlags::Profile;
    CHECK(!writer.Publish(RS::ReflectionViewCount,false));
    CHECK(!packet->FrameSerial);
    CHECK(writer.Publish(0,false));
    CHECK((frame.Flags & RS::ReflectionFlags::Profile)!=0u);
    packet->Result = RS::Status::Ready;
    CHECK(!writer.BeginUpdate(2));
    packet->SeenSerial = packet->Serial;
    packet->Result = RS::Status::Failed;
    CHECK(!writer.BeginUpdate(2));
    CHECK(packet->TextureBytes && packet->GeometryBytes && packet->BillboardCount);
    packet->Result = RS::Status::Ready;
    CHECK(writer.BeginUpdate(2) == &frame);
    CHECK(packet->MotionOnly && frame.FrameIndex == 2);
    CHECK(!packet->TextureBytes && !packet->GeometryBytes && !packet->BillboardCount);
    CHECK(packet->InstanceCount == 1 && packet->Instances[0].DiffuseTextureSlot == 1);
    CHECK(!writer.Place(packet->Instances[0],false));
    const std::array<float,9> vertices{0,0,0, 1,0,0, 0,1,0};
    const std::array<uint32_t,3> indices{0,1,2};
    CHECK(!writer.Mesh({2,3,3,0,0},{RS::Raw(vertices),RS::Raw(indices)}));
    CHECK(!packet->GeometryBytes && packet->InstanceCount == 1);
}

static auto SceneFile()
{
#ifdef _WIN32
    // CRT tmpfile may require write access to the root of the current drive.
    const auto path = std::filesystem::temp_directory_path() /
        (L"fusionfix-scene-" + std::to_wstring(_getpid()) + L".tmp");
    auto* stream = _wfopen(path.c_str(),L"w+bxD");
#else
    auto* stream = std::tmpfile();
#endif
    return std::unique_ptr<std::FILE,decltype(&std::fclose)>(stream,std::fclose);
}

TEST(scene_fog_and_sampling_round_trip_with_older_frames)
{
    CHECK((RS::CameraSampling::Interactive & RS::CameraSampling::Reference)==0u);
    CHECK((RS::CameraSampling::Interactive & ~RS::CameraSampling::DiffuseContinuation)==31u);
    namespace A = RS::Archive;
    auto packet = std::make_unique<RS::Packet>();
    for (unsigned format : {6u,7u,8u})
    {
        auto file = SceneFile();
        CHECK(file);
        if (!file) return;
        auto& frame = packet->Frame;
        frame.BlasBudgetMiB = RS::MinBlasBudgetMiB;
        frame.NearClip = 0.05f;
        frame.FarClip = 4500.f;
        frame.Sampling = RS::CameraSampling::Interactive;
        frame.CameraBudgetMs = 24u;
        frame.HeightFog[0] = 0.002f;
        frame.HeightFog[1] = 0.01f;
        frame.HeightFog[2] = 1.2f;
        frame.HeightFog[3] = 0.7f;
        frame.SecondaryDistant[3] = 1u << 31;
        frame.Materials.CutoutReference[3] = 0.25f;
        packet->BillboardCount = 1;
        packet->Billboards[0].Rotation = 0.75f;
        auto data = A::Encode(*packet,1920,1080,0,true);
        A::Header header{};
        header.count = 1;
        if (format<8)
        {
            header.format = format;
            header.protocol = format==6 ? 47u : 50u;
            header.frameBytes = format==6 ? A::MaterialFrameBytes : offsetof(RS::FrameData,Sampling);
            auto at = data.begin()+sizeof(A::Record)+sizeof(A::FrameExtras)+header.frameBytes;
            data.erase(at,at+(sizeof(frame)-header.frameBytes));
        }
        const auto checksum = A::Checksum(data.data(),data.size());
        std::memcpy(data.data()+offsetof(A::Record,checksum),&checksum,sizeof(checksum));
        CHECK(std::fwrite(&header,sizeof(header),1,file.get()) == 1);
        CHECK(std::fwrite(data.data(),data.size(),1,file.get()) == 1);
        std::rewind(file.get());
        frame.HeightFog[0] = 10.f;
        frame.Materials.CutoutReference[3] = 0.f;
        packet->Billboards[0] = {};
        A::Reader reader(file.get());
        reader.Next(*packet);
        CHECK(frame.Sampling == (format<8 ? 0u : RS::CameraSampling::Interactive));
        CHECK(frame.CameraBudgetMs == (format<8 ? 0u : 24u));
        CHECK(frame.HeightFog[0] == (format==6 ? 0.f : 0.002f));
        CHECK(frame.HeightFog[3] == (format==6 ? 0.f : 0.7f));
        CHECK(frame.SecondaryDistant[3] == (format==6 ? 0u : (1u << 31)));
        CHECK(frame.Materials.CutoutReference[3] == 0.25f);
        CHECK(packet->Billboards[0].Rotation == 0.75f);
    }
}

TEST(scene_lighting_retains_static_geometry_and_separates_light_motion_from_cuts)
{
    auto file = SceneFile();
    CHECK(file);
    if (!file) return;
    {
        auto source = std::make_unique<RS::Packet>();
        LightingStudy::Write(file.get(),*source);
    }
    std::rewind(file.get());
    RS::Archive::Reader reader(file.get());
    CHECK(reader.Count()==192);
    auto packet = std::make_unique<RS::Packet>();
    float previousX=0, previousY=0, previousBeam=0;
    for (uint32_t i=0; i<reader.Count(); ++i)
    {
        const auto r = reader.Next(*packet);
        const auto& f = packet->Frame;
        CHECK(r.changed==(i==0) && (r.geometry!=0)==(i==0) && (r.textures!=0)==(i==0));
        CHECK(r.width==1280 && r.height==720 && f.FrameIndex==i+1);
        CHECK(f.Fx.Debug == 0 && packet->RasterDisabled == 0);
        CHECK((f.Flags & RS::ReflectionFlags::Enabled) != 0);
        CHECK(f.Sampling==RS::CameraSampling::Interactive);
        CHECK(packet->InstanceCount==36 && !packet->DynamicCount);
        CHECK(packet->Instances[0].MaterialSlots==(LightingStudy::Matte<<16));
        CHECK(packet->Instances[0].Flags & RS::InstanceFlags::Masonry);
        CHECK(packet->Instances[35].Flags & RS::InstanceFlags::Emissive);
        const bool cut = i==0 || i==64 || i==128;
        CHECK(bool(f.Flags & RS::ReflectionFlags::HistoryValid)==!cut);
        CHECK(bool(f.Flags & RS::ReflectionFlags::ResetCache)==cut);
        const bool moved = f.EyePosition[0]!=previousX || f.EyePosition[1]!=previousY;
        CHECK(moved==(cut || (i%64>=16 && i%64<32)));
        previousX=f.EyePosition[0];
        previousY=f.EyePosition[1];
        const bool beam = i>=160 && i<184;
        CHECK(f.LightCount==(beam ? 18u : 17u));
        CHECK(f.Lights[16].Flags & RS::LightFlags::Window);
        if (beam)
        {
            const auto& light = f.Lights[17];
            CHECK(light.Flags & RS::LightFlags::MovingSource);
            CHECK(light.Flags & RS::LightFlags::Spot);
            CHECK(light.HalfSpacing>0 && light.Position[0]>previousBeam);
            previousBeam=light.Position[0];
        }
    }
}

TEST(scene_effects_keep_depth_order_and_texture_updates)
{
    auto file = SceneFile();
    CHECK(file);
    if (!file) return;
    {
        auto source = std::make_unique<RS::Packet>();
        EffectStudy::Write(file.get(),*source);
    }
    std::rewind(file.get());
    RS::Archive::Reader reader(file.get());
    CHECK(reader.Count() == EffectStudy::Frames);
    auto packet = std::make_unique<RS::Packet>();
    std::vector<RS::Billboard> upload(RS::MaxBillboards);
    constexpr size_t stride = sizeof(RS::TextureRecord)+64*64*4;
    for (uint32_t i=0; i<reader.Count(); ++i)
    {
        const auto r = reader.Next(*packet);
        CHECK(r.changed && r.motionOnly == (i != 0));
        CHECK(r.instances == 1 && !r.moving && (r.geometry != 0) == (i == 0));
        CHECK(RS::Archive::InstanceBytes(r) == (i ? 0 : sizeof(RS::Instance)));
        CHECK(packet->Instances[0].Id == 1 && packet->Instances[0].DiffuseTextureSlot == 1);
        CHECK(packet->Frame.FrameIndex == i+1);
        const bool floorUpdate = !i || i == EffectStudy::FloorChange;
        CHECK(r.textures == stride*(floorUpdate ? 2 : 1));
        const auto* panel = packet->TextureData+(floorUpdate ? stride : 0);
        RS::TextureRecord record{};
        std::memcpy(&record,panel,sizeof(record));
        CHECK(record.Slot == 2 && record.Width == 64 && record.Height == 64);
        const auto* row = panel+sizeof(record);
        CHECK(row[4*3*i] == 255);
        CHECK(row[4*((3*i+63)%64)] != 255);
        CHECK(packet->BillboardCount == 98);
        CHECK(RS::CopyCameraEffects(upload.data(),*packet,[](uint32_t){ return false; }) == 96);
        CHECK(RS::CopyCameraEffects(upload.data(),*packet,[](uint32_t slot){ return slot == 2; }) == 98);
        for (unsigned j=0; j<96; ++j)
        {
            CHECK(upload[j].Color[j/32] == 1);
            CHECK(upload[j].Rotation == packet->Billboards[j+2].Rotation);
        }
        CHECK(upload[96].TextureSlot == 2 && upload[97].Corners[2].UV == 0x3c000000);
    }
}

TEST(scene_transmission_keeps_geometry_and_animates_control_channels)
{
    auto file = SceneFile();
    CHECK(file);
    if (!file) return;
    {
        auto source = std::make_unique<RS::Packet>();
        TransmissionStudy::Write(file.get(),*source);
    }
    std::rewind(file.get());
    RS::Archive::Reader reader(file.get());
    CHECK(reader.Count() == 5);
    auto packet = std::make_unique<RS::Packet>();
    for (uint32_t i=0; i<reader.Count(); ++i)
    {
        const auto r = reader.Next(*packet);
        CHECK((r.changed != 0) == (i == 0));
        CHECK((r.geometry != 0) == (i == 0));
        CHECK((r.textures != 0) == (i == 0));
        CHECK(RS::Archive::InstanceBytes(r) == (i ? 0 : 9*sizeof(RS::Instance)));
        CHECK(packet->InstanceCount == 9 && !packet->DynamicCount);
        CHECK(packet->Frame.FrameIndex == i+1);
        CHECK(((packet->Frame.Flags & RS::ReflectionFlags::HistoryValid) != 0) == (i != 0));
        const auto& items = packet->Instances;
        // The virtual eye lies across the reflecting plane. Its rays must
        // cross the centres of each inset, blue filter and outer panel.
        const float eye = 2*items[0].Transform[1][3]-packet->Frame.EyePosition[1];
        for (unsigned side=0; side<2; ++side)
        {
            const auto& filter = items[2+side];
            const auto& panel = items[4+2*side];
            const auto& inset = items[7+side];
            const auto slope = [eye](const RS::Instance& item)
            {
                return item.Transform[0][3]/(eye-item.Transform[1][3]);
            };
            CHECK(std::abs(slope(inset)-slope(panel)) < 1e-5f);
            CHECK(std::abs(slope(filter)-slope(panel)) < 1e-5f);
            CHECK(inset.Transform[1][3] < packet->Frame.EyePosition[1]);
            CHECK(inset.Transform[1][3] > filter.Transform[1][3]);
            CHECK(inset.Transform[1][3] > panel.Transform[1][3]);
            CHECK((filter.Transform[1][3] > panel.Transform[1][3]) == (side == 0));
            CHECK(inset.DiffuseTextureSlot == 3 && inset.Id == items[5].Id);
            CHECK(filter.DiffuseTextureSlot == 2 && panel.DiffuseTextureSlot == 1);
        }
        CHECK(items[4].Id == items[6].Id && items[4].Id != items[5].Id);
        if (!i)
        {
            // The final stream on each panel is RGBA8 with the channel in alpha.
            unsigned panels = 0;
            for (size_t cursor=0; cursor<r.geometry;)
            {
                RS::Geometry mesh{};
                const uint8_t* data = nullptr;
                const bool valid = RS::ReadGeometry(*packet,cursor,mesh,data);
                CHECK(valid);
                if (!valid) break;
                if (!(mesh.Flags & RS::GeometryFlags::Emissive)) continue;
                ++panels;
                CHECK(mesh.Id == items[4].Id || mesh.Id == items[5].Id);
                const bool colored = (mesh.Flags & RS::GeometryFlags::HasColors) != 0;
                CHECK(colored);
                if (!colored) continue;
                const auto* colors = packet->GeometryData+cursor-4*mesh.Vertices;
                for (uint32_t j=0; j<mesh.Vertices; ++j)
                    CHECK(colors[j*4+3] == (mesh.Id == items[5].Id ? 1 : 0));
            }
            CHECK(panels == 2);
            constexpr size_t stride = sizeof(RS::TextureRecord)+4*4*4;
            CHECK(r.textures == 3*stride);
            RS::TextureRecord inset{};
            std::memcpy(&inset,packet->TextureData+2*stride,sizeof(inset));
            CHECK(inset.Slot == 3 && inset.Width == 4 && inset.Height == 4);
            const auto* rgba = packet->TextureData+2*stride+sizeof(inset);
            for (unsigned j=0; j<16; ++j) CHECK(rgba[4*j+3] == 128);
        }
        for (unsigned j=4; j<9; ++j)
            CHECK(RS::EmissionControl::Row(items[j]) == 1);
        const auto& fx = packet->Frame.Fx;
        const bool dense = i >= 3;
        CHECK(fx.Particles == (dense ? 64u : i == 1 ? 6u : 4u) && !fx.Distant);
        CHECK(DxrReflections::SpriteGroups::Enabled(fx) == (i == 4));
        for (unsigned side=0; side<2; ++side)
        {
            const unsigned copies = dense ? 31u : 1u;
            const unsigned base = (copies+1)*side;
            const unsigned rear = base+(i < 2 ? 1 : 0);
            const auto& nearGlow = fx.Particle[base+(i < 2 ? 0 : copies)];
            const auto& farGlow = fx.Particle[rear];
            float energy = 0;
            for (unsigned j=0; j<copies; ++j)
            {
                const auto& glow = fx.Particle[rear+j];
                CHECK(glow.Radius == farGlow.Radius);
                for (unsigned k=0; k<3; ++k)
                    CHECK(glow.Position[k] == farGlow.Position[k] && glow.Color[k] == 4.f);
                energy += glow.Opacity*glow.Color[0];
            }
            CHECK(std::abs(energy-4.f) < 1e-5f && nearGlow.Opacity == 0.5f);
            const float nearDepth = eye-nearGlow.Position[1], farDepth = eye-farGlow.Position[1];
            CHECK(nearDepth < farDepth);
            CHECK(nearGlow.Position[1] > items[2+side].Transform[1][3]);
            CHECK((farGlow.Position[1] < items[2+side].Transform[1][3]) == (side == 0));
            CHECK(std::abs(nearGlow.Position[0]/nearDepth-farGlow.Position[0]/farDepth) < 1e-5f);
            CHECK(std::abs((nearGlow.Position[2]-1.5f)/nearDepth-(farGlow.Position[2]-1.5f)/farDepth) < 1e-5f);
        }
        if (i == 1)
        {
            CHECK(fx.Particle[4].Position[1]+fx.ParticleShape[4][2] < items[5].Transform[1][3]);
            CHECK(fx.Particle[5].Position[1] > items[5].Transform[1][3]);
            CHECK(fx.Particle[4].Color[1] == 6 && fx.Particle[5].Color[0] == 6);
        }
        const auto& gains = fx.Dimmers[0];
        CHECK(gains[0] == 1.f && gains[1] == (i == 1 ? 0.f : 1.f));
        CHECK(gains[15] == 6.f);
    }
}

TEST(scene_gi_shortcut_respects_staggered_sun_refresh_and_contact_distance)
{
    using namespace DxrReflections;
    for (unsigned frame = 0; frame < 4; ++frame)
    {
        unsigned refresh = 0, skippable = 0;
        for (unsigned tile = 0; tile < 4; ++tile)
        {
            const unsigned phase = SunShadowPhase(frame,8*tile,8);
            CHECK(phase == SunShadowPhase(frame,8*tile+7,15));
            CHECK(!CanSkipSunPass(17.99f,phase));
            if (phase == 0) ++refresh;
            if (phase == 0 || phase == 2) CHECK(!CanSkipSunPass(50.f,phase));
            if (CanSkipSunPass(50.f,phase)) ++skippable;
        }
        CHECK(refresh == 1 && skippable == 2);
    }
}

TEST(scene_far_shadow_reuse_keeps_near_motion_and_vehicle_edges_fresh)
{
    using namespace DxrReflections;
    CHECK(!FarShadowReuse(35.f,0.f,0u));
    CHECK(!FarShadowReuse(40.f,0.26f,0u));
    CHECK(!FarShadowReuse(40.f,0.f,2u));
    CHECK(FarShadowReuse(40.f,0.25f,1u));
    CHECK(ShadowHistoryWeight(16.f,0.f) == 1.f);
    CHECK(ShadowHistoryWeight(0.f,1.f) > 0.44f);
    CHECK(ShadowHistoryWeight(16.f,1.f) < 0.11f);
}

TEST(scene_fog_depth_masks_cover_paired_cones_and_partial_light_words)
{
    using namespace DxrReflections;
    const float eye[3]{};
    RS::Light light{};
    light.Flags = RS::LightFlags::Spot;
    light.HalfSpacing = 0.9f;
    light.Position[0] = 45.f;
    light.InverseRadius = 1.f/30.f;
    for (unsigned slices : {16u,20u,24u,28u,32u})
        for (float direction : {-1.f,1.f})
            for (float aperture : {0.1f,0.7f,0.99f})
            {
                light.Direction[0] = direction;
                light.OuterCos = aperture;
                const LightBounds bounds(light);
                FogDepthMasks masks;
                masks.Add(255,light,bounds,eye,slices);
                CHECK(masks.words[0][7] == 0u);
                CHECK(masks.words[slices-1][7] == 0u);
                bool hit = false;
                for (unsigned k=0; k<slices; ++k)
                {
                    const float depth = 48.f*float(k*k+(k+1)*(k+1))/float(slices*slices);
                    const float along = (depth-45.f)*direction;
                    if (along >= 0.f && along <= bounds.reach)
                    {
                        CHECK(masks.words[k][7] == (1u << 31));
                        hit = true;
                    }
                    if (aperture > 0.98f && along < -8.f) CHECK(!masks.words[k][7]);
                }
                CHECK(hit);
            }
}

TEST(texture_backlog_reserves_for_approach_then_age_and_expires_unseen_requests)
{
    RS::TextureBacklog<unsigned,std::hash<unsigned>> q;
    q.Begin(1,12);
    CHECK(q.Available(1,12) == 12);
    q.Defer(1,0);
    q.Defer(2,q.Priority(100.f,-1.f));
    q.Defer(3,q.Priority(100.f,1.f));
    q.Begin(2,12);
    CHECK(q.Available(3,2) == 2);
    CHECK(q.Available(2,2) == 0);
    CHECK(q.Available(1,12) == 10);
    q.Complete(3);
    CHECK(q.Available(2,2) == 2 && q.served == 1 && q.longest == 1);
    for (unsigned frame=3; frame<=10; ++frame)
    {
        q.Defer(1,0);
        q.Defer(frame+10,6);
        q.Begin(frame,12);
    }
    CHECK(!q.waiting.contains(2));
    CHECK(q.Available(1,2) == 2 && q.Available(20,2) == 0);
    q.Begin(11,12);
    CHECK(q.waiting.empty() && q.reserved == 0);
}

TEST(texture_backlog_protects_large_aged_decodes_without_increasing_capacity)
{
    RS::TextureBacklog<unsigned,std::hash<unsigned>> q;
    q.Begin(1,20);
    for (unsigned frame = 2; frame <= 7; ++frame)
    {
        q.Defer(1,6,16);
        q.Defer(2,0);
        q.Begin(frame,20);
    }
    CHECK(q.Available(2,20) == 4);
    CHECK(q.Available(1,16) == 16);
    CHECK(q.Available(2,3) == 0);
    q.Complete(1);
    CHECK(q.Available(2,4) == 4);
}

TEST(scene_upload_budget_spreads_new_poses_without_starving_reserved_lanes)
{
    RS::UploadBudget b{};
    b.Begin(48);
    CHECK(b.MeshCost(false,48) == 1);
    CHECK(b.MeshCost(false,48,6141) == 1);
    CHECK(b.MeshCost(false,48,6144) == 2);
    CHECK(b.MeshCost(false,48,30000) == 5);
    CHECK(b.MeshCost(true,48,30000) == 9);
    CHECK(b.MeshCost(true,8,30000) == 4);
    CHECK(!RS::UploadBudget{}.Admit(b.Actor,b.MeshCost(true,0)));
    for (unsigned i=0; i<9; ++i) CHECK(b.Admit(b.Actor,b.MeshCost(true,48)));
    CHECK(!b.Admit(b.Actor,b.MeshCost(true,48)));
    CHECK(b.Admit(b.World,3));
    b.Begin(8);
    b.remaining = {12,3,3};
    CHECK(b.Admit(b.Actor,b.MeshCost(true,8)));
    CHECK(b.Admit(b.Rigid,2));
    CHECK(b.Admit(b.World,2));
}

TEST(scene_admission_reserves_busy_lanes_and_lends_idle_capacity)
{
    RS::UploadBudget b{};
    b.Begin(8);
    b.remaining = {12,3,0};
    CHECK(b.Admit(b.Actor,6));
    CHECK(!b.Admit(b.Actor,1));
    CHECK(b.Admit(b.Rigid,2));
    CHECK(!b.Admit(b.World,1));
}

TEST(scene_placement_cursor_counts_repeated_materials_and_revisited_groups)
{
    RS::PlacementSets sets;
    RS::PlacementSets::Cursor cursor;
    sets.Begin(1);
    auto& first = sets.Expect(15,cursor);
    CHECK(&sets.Expect(15,cursor) == &first);
    auto& other = sets.Expect(17,cursor);
    CHECK(&sets.Expect(15,cursor) == &first);
    CHECK(first.expected == 3 && other.expected == 1);
}

TEST(scene_complete_sets_wait_for_residency_and_drop_removed_owners)
{
    RS::PlacementSets sets;
    using Reason = RS::PlacementSets::Reason;
    RS::Instance items[6]{};
    uint32_t count = 2;
    const auto commit = [&]() {
        return sets.Commit(items,count,6,[](const auto&){ return true; },
            [](auto&,const auto&){},[](uint64_t,const auto&,bool){});
    };
    sets.Begin(1);
    items[0].Id = 11;
    items[1].Id = 12;
    sets.Expect(5).slots.push_back(0);
    sets.Expect(5).slots.push_back(1);
    CHECK(commit().pending == 0);
    sets.Begin(2);
    items[0].Id = 13;
    count = 1;
    sets.Expect(5).slots.push_back(0);
    sets.Expect(5).Reject(Reason::Upload);
    auto r = commit();
    CHECK(r.pending == 1 && r.pinned == 1 && r.kept == 1);
    CHECK(count == 3 && items[0].ResidencyOnly());
    CHECK(items[1].Id == 11 && items[2].Id == 12 && !items[1].ResidencyOnly());
    sets.Begin(3);
    items[0].Contact = 0;
    count = 1;
    sets.Expect(5).slots.push_back(0);
    sets.Find(5)->Reject(Reason::Awaiting);
    const auto waiting = commit();
    CHECK(waiting.kept == 1 && waiting.awaiting == 1);
    sets.Begin(4);
    count = 0;
    CHECK(commit().pending == 0);
    sets.Begin(5);
    sets.Expect(5).Reject(Reason::Source);
    CHECK(commit().kept == 0 && count == 0);
}

TEST(scene_light_proposal_keeps_dense_order_and_excludes_special_sources)
{
    DxrReflections::LightProposal proposal{};
    RS::Light light{};
    light.Position[0] = 15.f;
    light.InverseRadius = 0.25f;
    light.Color[1] = 5.f;
    proposal.Add(31,light);
    proposal.Add(32,light);
    light.Position[0] = -3.f;
    light.InverseRadius = 0.125f;
    light.Color[2] = 7.f;
    proposal.Add(0,light);
    proposal.Add(255,light);
    for (auto flag : {RS::LightFlags::Fill,RS::LightFlags::MovingSource,
        RS::LightFlags::Emergency,RS::LightFlags::FixedSource})
    {
        light.Flags = flag;
        proposal.Add(1,light);
    }
    light.Flags = RS::LightFlags::Spot;
    light.HalfSpacing = 0.5f;
    proposal.Add(2,light);
    CHECK(proposal.masks[0]==0x80000001u && proposal.masks[1]==1u);
    CHECK(proposal.masks[7]==0x80000000u && !proposal.masks[6]);
    CHECK(proposal.nodes[0].lo[0]==-3.f && proposal.nodes[0].hi[0]==15.f);
    CHECK(proposal.nodes[0].power==12.f && proposal.nodes[0].inverseRadius==0.125f);
    CHECK(proposal.nodes[1].lo[0]==15.f && proposal.nodes[1].power==5.f);
}

TEST(scene_height_lists_and_receiver_bounds)
{
    DxrReflections::HeightMasks masks{};
    masks.Add(0.f,4.f,0,255);
    masks.Add(-4.f,0.f,8,2);
    masks.Add(8.f,1.f,9,15);
    CHECK(masks.rows[30][7]==0x80000000u && masks.rows[33][7]==0x80000000u);
    CHECK(masks.rows[34][7]==0 && masks.rows[30][8]==4u && masks.rows[31][8]==4u);
    CHECK(masks.rows[34][9]==32768u && masks.rows[32][9]==0);
    DxrReflections::ReceiverVolume volume{};
    float eye[3]{},low[3]{-1,-1,48},high[3]{1,1,55},outside[3]{0,0,127};
    CHECK(volume.Reaches(eye,1.f));
    volume.Begin(eye);
    volume.Add(low,high);
    CHECK(!volume.Reaches(eye,8.f) && volume.Reaches(eye,48.f));
    CHECK(volume.Reaches(outside,8.f));
    volume.Add(high,low);
    CHECK(volume.Reaches(eye,1.f));
}

TEST(d3d9_texture_projection_and_dxr_agree_at_full_and_half_resolution)
{
    using Raster = GtaIV::D3D9Raster;
    for (const int width : { 1280, 1919, 1920 })
    {
        const int height = width == 1280 ? 800 : 1080;
        const Raster raster(width, height);
        for (const float jitter : { -0.375f, 0.f, 0.25f })
        {
            // A point projects to window (320,180) before jitter.
            const float dxrU = (320.f + Raster::Offset(jitter)) / width;
            const float dxrV = (180.f + Raster::Offset(jitter)) / height;
            constexpr float w = 16.f;
            float x = w * (2.f * (320.f + jitter) / width - 1.f);
            float y = w * (1.f - 2.f * (180.f + jitter) / height);
            raster.Project(x, y, w);
            const float u = 0.5f * (x / w + 1.f);
            const float v = 0.5f * (1.f - y / w);
            CHECK(std::abs(u - dxrU) < 1e-7f);
            CHECK(std::abs(v - dxrV) < 1e-7f);
            // The storefront shader projects into a half-size texture
            // using normalized offsets in full-resolution render pixels.
            const float glassU = 320.f / width + Raster::OffsetUV(jitter, width);
            const float glassV = 180.f / height + Raster::OffsetUV(jitter, height);
            CHECK(std::abs(glassU - dxrU) < 1e-7f);
            CHECK(std::abs(glassV - dxrV) < 1e-7f);
        }
    }
}

TEST(occlusion_grid_projects_world_points_into_the_captured_depth_tile)
{
    for (const int width : {853,1280,1919})
    {
        const int height = width == 853 ? 533 : 800;
        const int block = width > 1280 ? 16 : 4;
        // The point (1,0,0) projects just before two block boundaries.
        // Clip W includes both a directional and a translation term.
        constexpr float w = 8.f;
        float matrix[4][4]{};
        matrix[0][3] = 2.f;
        matrix[3][3] = 6.f;
        matrix[3][0] = w * (2.f * 319.75f / width - 1.f);
        matrix[3][1] = w * (1.f - 2.f * 159.75f / height);
        GtaIV::D3D9Raster(width,height).ProjectPoints(matrix);
        const float u = 0.5f + 0.5f * (matrix[0][0] + matrix[3][0]) / w;
        const float v = 0.5f - 0.5f * (matrix[0][1] + matrix[3][1]) / w;
        CHECK(std::abs(u * width - 320.25f) < 0.001f);
        CHECK(std::abs(v * height - 160.25f) < 0.001f);
        CHECK(matrix[0][3] + matrix[3][3] == w);
        const auto texel = RS::OcclusionRect::Select(u,u,v,v,float(width)/block,float(height)/block,
            (width+block-1)/block,(height+block-1)/block,12);
        CHECK(texel.level == 0 && texel.x0 == 320 / block && texel.y0 == 160 / block);
    }
}

TEST(cloud_history_projects_jittered_directions_at_the_previous_depth_resolution)
{
    using Raster = GtaIV::D3D9Raster;
    for (int width : {1280, 1919})
    {
        const int height = width == 1280 ? 800 : 1079;
        const Raster raster(width, height);
        for (float jitter : {-0.375f, 0.f, 0.25f})
        {
            // An oblique camera gives all three rows a nonzero clip W.
            float m[4][4] = {{1,0,0,0.5f},{0,1,0,0.25f},{0,0,1,1},{5,6,7,8}};
            for (int i = 0; i < 3; ++i)
            {
                m[i][0] += 2.f * jitter / width * m[i][3];
                m[i][1] -= 2.f * jitter / height * m[i][3];
            }
            raster.ProjectDirections(m);
            const auto clip = [&](int column) {
                return 0.25f*m[0][column] + 0.5f*m[1][column] + m[2][column];
            };
            CHECK(clip(3) == 1.25f);
            CHECK(std::abs(0.5f + 0.5f*clip(0)/clip(3) - (0.6f + Raster::OffsetUV(jitter,width))) < 2e-7f);
            CHECK(std::abs(0.5f - 0.5f*clip(1)/clip(3) - (0.3f + Raster::OffsetUV(jitter,height))) < 2e-7f);
            CHECK(m[3][0] == 5.f && m[3][1] == 6.f);
        }
    }
}

TEST(d3d9_lighting_history_accounts_for_the_raster_origin_on_resize)
{
    using Raster = GtaIV::D3D9Raster;
    using UpscaleInput::LightingHistoryPixel;
    const float current = 320.5f - Raster::Offset(0.25f);
    const float previousOffset = Raster::Offset(-0.25f);
    CHECK(LightingHistoryPixel(current, 1.f, previousOffset) == 320.f);
    CHECK(LightingHistoryPixel(current, 0.75f, previousOffset) == 240.0625f);
    CHECK(LightingHistoryPixel(current, 1.5f, previousOffset) == 479.875f);
    // Negative camera motion crosses the left edge before previous jitter.
    CHECK(!RasterHistory::InsideRaster(0.5f - Raster::Offset(0.f) - 0.25f, 20.f, 1280u, 800u));
}

TEST(d3d9_receivers_follow_the_depth_sample_at_grazing_angles)
{
    auto frame = std::make_unique<RS::FrameData>();
    const float current[2]{-0.25f, 0.125f};
    const float previous[2]{0.375f, -0.25f};
    RayTracingSceneProtocol::SetRasterOffsets(*frame, current, previous);
    for (int axis = 0; axis < 2; ++axis)
    {
        const float projection = 384.5f - frame->Jitter[axis];
        CHECK(projection == 384.f - current[axis]);
        CHECK(projection + frame->PreviousJitter[axis] == 384.5f + previous[axis] - current[axis]);
    }

    // On a level road the ray parameter is inversely proportional to
    // the vertical distance from the horizon. Half a pixel at this angle
    // puts a 16 m receiver outside its confirmation interval.
    const float still[2]{};
    RayTracingSceneProtocol::SetRasterOffsets(*frame, still, still);
    constexpr float horizon = 221.f, row = 383.f, depth = 16.f;
    const auto hit = [](float y) { return depth * (row - horizon) / (y - horizon); };
    const float tolerance = DxrReflections::ReceiverTolerance(depth);
    CHECK(std::abs(hit(row + 0.5f) - depth) > tolerance);
    CHECK(std::abs(hit(row + 0.5f - frame->Jitter[1]) - depth) < tolerance);
}

TEST(scene_selective_receivers_share_queries_and_respect_budget)
{
    using namespace DxrReflections;
    CHECK(ReceiverMask(0.f,0.f,true,true)==0u);
    CHECK(ReceiverMask(2.f,0.f,false,false)==0u);
    CHECK(ReceiverMask(2.f,0.f,true,true)==(ReflectSurface | LightSurface));
    CHECK(ReceiverMask(2.f,0.f,false,true)==LightSurface);
    CHECK(ReceiverMask(44.9f,0.f,true,false)==ReflectSurface);
    CHECK(ReceiverMask(45.f,0.f,true,true)==LightSurface);
    CHECK(ReceiverMask(60.f,1.f,true,true)==0u);
    CHECK(ReceiverMask(99.f,0.f,true,true)==LightSurface);
    CHECK(ReceiverMask(100.f,0.f,true,true)==0u);
    CHECK(ReceiverTolerance(1.f)==0.025f);
    CHECK(ReceiverTolerance(90.f)==0.15f);
    CHECK(std::abs(ReceiverTolerance(20.f)-0.06f)<1e-6f);
}

TEST(scene_light_identity_wrap_keeps_a_matched_zero_tag)
{
    DxrReflections::LightHistory history;
    RS::Light lights[RS::MaxLights]{};
    uint32_t mapping[RS::MaxLights/2]{};
    for (unsigned i=0;i<RS::MaxLights;++i)
    {
        lights[i].Position[0]=float(i);
        lights[i].Color[0]=1.f;
    }
    for (unsigned i=0;i<65536/RS::MaxLights;++i)
    {
        history.Reset();
        history.Prepare(lights,RS::MaxLights,mapping);
    }
    CHECK(lights[255].Pad[1]==0.f);
    CHECK(mapping[127]==0u);
    std::swap(lights[0],lights[255]);
    history.Prepare(lights,RS::MaxLights,mapping);
    CHECK(lights[0].Pad[1]==0.f);
    CHECK((mapping[127]>>16)==1u);
    CHECK((mapping[0]&65535u)==256u);
    CHECK(DxrReflections::RemappedLightIndex(mapping[0],0u)==255u);
    CHECK(DxrReflections::CanReuseFogIncident(0x1ffu,DxrReflections::RemappedLightIndex(mapping[127],255u),RS::MaxLights));
}

TEST(scene_fog_preserves_an_explicit_zero_boost_and_fully_attenuated_background)
{
    auto frame = std::make_unique<RS::FrameData>();
    constexpr float density = 0.0015f;
    for (float aerial : {0.f,0.5f*density,density,2.f*density})
    {
        RayTracingSceneProtocol::SetVolumeFog(*frame,density,aerial,2.f);
        const float remaining = (std::max)(0.f,density-aerial);
        CHECK(frame->FogDensity == remaining);
        CHECK(frame->FogLightDensity == 2.f*density);
        RayTracingSceneProtocol::SetVolumeFog(*frame,density,aerial,0.f);
        CHECK(frame->FogDensity == remaining);
        CHECK(frame->FogLightDensity == 0.f);
    }
}

TEST(scene_fog_keeps_independent_apertures_separate_from_reservoir_weight)
{
    using namespace DxrReflections;
    FogReservoir r{};
    const auto single = FogWeights(2.f,9.f,false);
    CHECK(single.first == 2.f && single.second == 0.f);
    r = OfferFogLight(r,0u,single,2.f,0.99f);
    CHECK(r.id == 0u && r.apertures.first == 2.f && r.sum == 2.f);
    r.samples = 1u;
    // A temporal candidate wins with a normalized weight unlike its power.
    const auto pair = FogWeights(0.75f,0.25f,true);
    r = OfferFogLight(r,255u,pair,6.f,0.5f);
    CHECK(r.id == 255u && r.sum == 8.f && r.samples == 1u);
    CHECK(r.apertures.first == 0.375f && r.apertures.second == 0.125f);
    // The spatial tap can offer the same lamp with another normalization.
    r = OfferFogLight(r,255u,r.apertures,4.f,0.f);
    CHECK(r.id == 255u && r.sum == 12.f);
    r = OfferFogLight(r,1u,single,3.f,0.75f);
    CHECK(r.id == 255u && r.sum == 15.f);
    CHECK(r.apertures.first == 0.375f && r.apertures.second == 0.125f);
}

TEST(scene_fog_expires_replaced_lamps_but_keeps_reordered_and_sign_only_cells)
{
    using namespace DxrReflections;
    LightHistory history;
    RS::Light lights[RS::MaxLights]{};
    uint32_t mapping[RS::MaxLights/2]{};
    lights[0].Color[0] = 1.f;
    lights[1].Color[2] = 1.f;
    lights[1].Position[0] = 2.f;
    history.Prepare(lights,2,mapping);
    const unsigned red = (unsigned(lights[0].Pad[1]) << 16u) | 0x100u;
    const unsigned blue = (unsigned(lights[1].Pad[1]) << 16u) | 0x901u;
    // Switch red to equally bright green, and move blue up the ranking.
    lights[0].Color[0] = 0.f;
    lights[0].Color[1] = 1.f;
    std::swap(lights[0],lights[1]);
    history.Prepare(lights,2,mapping);
    const unsigned expired = RemappedLightIndex(mapping[0],0u);
    const unsigned retained = RemappedLightIndex(mapping[0],1u);
    CHECK(expired == ~0u && retained == 0u);
    CHECK(!CanReuseFogIncident(red,expired,2u));
    CHECK(CanReuseFogIncident(blue,retained,2u));
    CHECK(!CanReuseFogIncident(blue,retained,0u));
    CHECK(FogSampleCount(blue | FogFlashBit) == 9u);
    CHECK(!CanReuseFogIncident(blue | FogFlashBit,retained,2u));
    CHECK(!CanReuseFogIncident(FogFlashBit,expired,0u));
    CHECK(CanReuseFogIncident(0u,expired,0u));
}

TEST(scene_emitter_layer_ranges_and_blocker_tolerance)
{
    using namespace DxrReflections;
    CHECK(!EmitterOverlap(-1.f,16.f));
    CHECK(EmitterOverlap(0.01f,16.f) && EmitterOverlap(16.f,16.f));
    CHECK(!EmitterOverlap(16.01f,16.f) && !EmitterOverlap(14.f,13.f));
    // The rear layer receives its own single-technique weight even when
    // both layers are visible through the same partially transparent sign.
    const float p=0.25f, q=0.5f;
    const float front=GuideFactor(p,q,EmitterOverlap(12.f,13.f));
    const float rear=GuideFactor(p,q,EmitterOverlap(14.f,13.f));
    CHECK(std::abs(front-1.f/3.f)<1e-6f && rear==0.5f);
    CHECK(EmitterTolerance(true)<0.01f && EmitterTolerance(false)>0.01f);
    CHECK(DiffuseRayMin == 0.035f && EmitterReach == 16.f);
    for (float distance : {DiffuseRayMin,0.07f,0.25f,1.f,4.f,EmitterReach})
    {
        for (bool controlled : {false,true})
        {
            const float limit = SingleEmitterLimit(distance,controlled);
            CHECK(limit + EmitterTolerance(controlled) < distance);
            CHECK(distance - limit < EmitterTolerance(controlled) + 0.000005f);
        }
    }
    CHECK(SingleEmitterLimit(0.055f,false) < 0.035f);
    CHECK(SingleEmitterLimit(0.055f,true) > 0.035f);
    for (unsigned mask=0;mask<16;++mask)
        for (unsigned slot=0;slot<4;++slot)
            for (unsigned controlled=0;controlled<2;++controlled)
            {
                const unsigned updated=InsertControlBit(mask,slot,controlled!=0);
                CHECK(updated<16);
                for (unsigned i=0;i<4;++i)
                {
                    const unsigned expected=i==slot ? controlled : (mask>>(i>slot ? i-1 : i))&1u;
                    CHECK(((updated>>i)&1u)==expected);
                }
            }
}

TEST(scene_emitter_balance_preserves_overlapping_proposals)
{
    using namespace DxrReflections;
    // A perpendicular rectangle of area 4 at 2 m and two equiprobable
    // triangles spanning that rectangle give the same density per sr.
    CHECK(MeshDensityFromDistanceSquared(1,true,4,4)==1.f);
    CHECK(MeshDensityFromDistanceSquared(0.5f,false,4,4)==1.f);
    // At a grazing angle the chosen point remains on its own proposal.
    // A closer layer affects visibility but not this sampled distance.
    for (bool rectangle : {false,true})
        for (float det : {1e-8f,0.001f,0.75f,4.f})
            CHECK(MeshDensityFromDistanceSquared(0.25f,rectangle,25.f,det) == (rectangle ? 6.25f : 12.5f)/det);
    CHECK(MeshDensityFromDistanceSquared(0.25f,true,25.f,0.f) == 0.f);
    CHECK(MeshDensityFromDistanceSquared(0.25f,false,25.f,1e-9f) == 0.f);
    CHECK(SignDensity(1,1)==1.f && SignDensity(1,0.5f)==8.f);
    CHECK(CosineDensity(-1)==0.f && std::abs(CosineDensity(1)*3.14159265f-1)<1e-6f);
    CHECK(EmitterBalance(1e-10f,0)==1.f && GuideFactor(0.1f,0,true)==0.f);
    CHECK(GuideFactor(0.2f,0.1f,false)==1.f && GuideFactor(0.1f,0.2f,false)==0.5f);
    const float overlap = MeshDensityFromDistanceSquared(0.75f,true,4,4) + MeshDensityFromDistanceSquared(0.25f,false,1,2);
    CHECK(overlap == 1.f);
    for (float q : {overlap,0.00001f,0.05f,10000.f})
        for (float nl : {1e-8f,0.01f,0.35f,1.f})
        {
            const float p=CosineDensity(nl);
            const float power=p*EmitterBalance(p,q,true)+q*GuideFactor(p,q,true,true);
            CHECK(std::abs(power-p)<1e-6f*p);
            const float pair=PairProbability(p,q);
            CHECK(pair>=0.125f && pair<=0.875f);
            CHECK(std::abs(pair*(0.5f/pair)+(1.f-pair)*(0.5f/(1.f-pair))-1.f)<1e-6f);
            const float expected=p*EmitterBalance(p,q)+q*GuideFactor(p,q,true);
            CHECK(std::abs(expected-p)<1e-6f*p);
        }
}

TEST(scene_horizon_updates_only_changed_ranges)
{
    const std::vector<uint32_t> previous{1,2,3,4};
    const uint32_t data[]{1,2,7,4,5};
    auto range = RS::ChangedRange(previous,data,4);
    CHECK(range.begin == 2 && range.end == 3);
    range = RS::ChangedRange(previous,data,2);
    CHECK(range.begin == 2 && range.end == 2);
    range = RS::ChangedRange(previous,data,5);
    CHECK(range.begin == 2 && range.end == 5);
    range = RS::ChangedRange({},data,5);
    CHECK(range.begin == 0 && range.end == 5);
}

TEST(scene_missing_owner_keeps_offsets_until_grace_expires)
{
    RS::PlacementSets sets;
    RS::Instance items[4]{};
    uint32_t count = 2;
    std::array<uint64_t,RS::MaxTextureSlots+1> recycled{};
    const auto commit = [&]() {
        return sets.Commit(items,count,4,[](const auto&){ return true; },
            [&](auto& item,const auto& set){ RS::RefreshPlacement(item,set,items,recycled); },
            [](uint64_t,const auto&,bool){});
    };
    sets.Begin(1);
    items[0].Transform[0][3] = 10;
    items[1].Transform[0][3] = 12;
    sets.Expect(9).slots.push_back(0);
    sets.Expect(9).slots.push_back(1);
    CHECK(commit().pending == 0);
    sets.Begin(2);
    count = 0;
    sets.Missing(9,{14.f,0.f,0.f},17);
    CHECK(commit().kept == 1 && count == 2);
    CHECK(items[0].Transform[0][3] == 14 && items[1].Transform[0][3] == 16);
    sets.Begin(3);
    count = 0;
    sets.Missing(9,{20.f,0.f,0.f},47);
    CHECK(commit().kept == 0 && !count);
}

TEST(scene_effect_instances_remap_shared_faces_after_depth_sort_and_texture_filter)
{
    namespace B = RS::BillboardFlags;
    auto packet = std::make_unique<RS::Packet>();
    packet->Frame.WorldToClip[3][0] = 1.f;
    packet->BillboardCount = 5;
    auto* b = packet->Billboards;
    b[0].Flags = B::RequireTexture;
    b[0].Radius = 1;
    b[1].Flags = B::MeshFace;
    b[1].Corners[0].UV = 42;
    for (unsigned i=2; i<5; ++i)
    {
        b[i].Flags = B::MeshInstance;
        b[i].Radius = 1.f;
        b[i].Colors[0] = b[i].Colors[1] = 1;
        b[i].Position[0] = float(6-i);
    }
    b[2].Colors[1] = 2; // range includes a non-face
    std::vector<RS::Billboard> upload(RS::MaxBillboards);
    CHECK(RS::CopyCameraEffects(upload.data(),*packet,[](uint32_t){return false;}) == 4);
    CHECK(upload[0].Position[0] == 2 && upload[1].Position[0] == 3);
    CHECK(upload[0].Colors[0] == 3 && upload[1].Colors[0] == 3);
    CHECK(upload[2].Flags == B::MeshFace);
    CHECK(upload[3].Corners[0].UV == 42);
}

TEST(scene_glass_clips_crossing_boxes_without_disabling_offscreen_culling)
{
    const float matrix[4][4]{{1,0,0,0},{0,1,0,0},{0,0,1,0},{0,0,1,0}};
    float depth[36][64];
    for (auto& row : depth) std::fill_n(row,64,1000.f);
    DxrScene::GlassBounds pane{};
    for (unsigned i = 0; i < 8; ++i)
    {
        pane.corners[i][0] = 4.f + float(i&1);
        pane.corners[i][1] = (i&2) ? 0.1f : -0.1f;
        pane.corners[i][2] = (i&4) ? 2.f : -1.f;
    }
    CHECK(pane.Project(matrix,81.f,depth));
    for (auto& row : depth) for (float d : row) CHECK(d == 1000.f);
    for (auto& v : pane.corners) v[0] = 1.f;
    CHECK(pane.Project(matrix,81.f,depth));
    CHECK(depth[18][62] < 0.01f && depth[18][32] == 1000.f);
    for (auto& v : pane.corners) { v[0] = 0.f; v[2] = 3.f; }
    CHECK(pane.Project(matrix,81.f,depth));
    CHECK(depth[18][32] == 3.f);
    pane.corners[0][2] = std::numeric_limits<float>::quiet_NaN();
    CHECK(!pane.Project(matrix,81.f,depth));
}

TEST(screen_submission_only_confirms_the_matching_submitted_effects)
{
    namespace F = RS::ReflectionFlags;
    auto packet = std::make_unique<RS::Packet>();
    packet->Frame.Flags = F::AmbientOcclusion | F::DiffuseGI | F::LocalShadows;
    packet->FrameSerial = 11;
    packet->ScreenSerial = packet->LocalShadowSerial = 10;
    const RS::ScreenSubmission discarded{packet.get(),11,7000,packet->Frame.Flags,true};
    RS::ScreenSubmission{}.Publish();
    CHECK(packet->ScreenSerial == 10 && packet->LocalShadowSerial == 10);
    CHECK(!packet->DxrGpuUs);
    ++packet->FrameSerial;
    discarded.Publish();
    CHECK(packet->ScreenSerial == 10 && !packet->DxrGpuUs);

    RS::ScreenSubmission accepted{packet.get(),12,5800,F::AmbientOcclusion | F::Reservoirs,true};
    accepted.Publish();
    CHECK(packet->ScreenSerial == 12 && packet->DxrGpuUs == 5800);
    CHECK(packet->SkippedScreenEffects == F::DiffuseGI);
    CHECK(packet->LocalShadowSerial == 10);
    accepted.serial = ++packet->FrameSerial;
    accepted.activeFlags = packet->Frame.Flags;
    accepted.localPass = false;
    accepted.Publish();
    CHECK(packet->ScreenSerial == 13 && !packet->SkippedScreenEffects);
    CHECK(packet->LocalShadowSerial == 10);
    accepted.serial = ++packet->FrameSerial;
    accepted.localPass = true;
    accepted.Publish();
    CHECK(packet->ScreenSerial == 14 && packet->LocalShadowSerial == 14);
}

TEST(scene_screen_handoff_bridges_only_one_unfinished_evaluation)
{
    namespace F = RS::ReflectionFlags;
    const auto flags = F::AmbientOcclusion | F::HistoryValid;
    const auto requested = flags | F::DiffuseGI;
    const RS::ScreenHandoff last{100,50,flags};
    CHECK(last.Select(101,51,51,requested,false) == requested);
    CHECK(last.Select(101,51,51,requested,false,F::DiffuseGI) == flags);
    CHECK(last.Select(101,51,50,requested,true,F::AmbientOcclusion) == flags);
    CHECK(last.Select(101,51,50,requested,true) == flags);
    CHECK(last.Select(101,51,50,requested,false) == 0);
    CHECK(last.Select(101,51,50,F::AmbientOcclusion,true) == 0);
    CHECK(last.Select(102,51,50,requested,true) == 0);
    CHECK(last.Select(101,52,50,requested,true) == 0);
    CHECK(last.Select(101,51,49,requested,true) == 0);
    CHECK(RS::ScreenHandoff{}.Select(101,1,0,requested,true) == 0);
}

TEST(outdoor_contacts_require_local_shadow_confirmation_even_during_screen_handoff)
{
    namespace F = RS::ReflectionFlags;
    constexpr auto base = F::HistoryValid | F::DiffuseGI | F::Reservoirs;
    constexpr auto flags = base | F::LocalShadows;
    constexpr RS::ScreenHandoff last{100,50,flags};
    CHECK(last.Select(101,51,51,flags,false,0,51) == flags);
    CHECK(last.Select(101,51,51,flags,false,0,50) == base);
    CHECK(last.Select(101,51,51,flags,false,0,0) == base);
    CHECK(last.Select(101,51,50,flags,true,0,50) == flags);
    CHECK(last.Select(101,51,50,flags,true,0,51) == flags);
    CHECK(last.Select(101,51,50,flags,true,0,49) == base);
    CHECK(last.Select(101,51,50,flags,false,0,50) == 0u);
    CHECK(last.Select(101,51,50,base,true,0,50) == base);
    CHECK(last.Select(102,52,50,flags,true,0,50) == 0u);
    constexpr RS::ScreenHandoff reservoirsOnly{100,50,base};
    CHECK(reservoirsOnly.Select(101,51,50,flags,true,0,50) == base);
}

TEST(log_depth_matches_the_original_decode_across_camera_ranges)
{
    for (float nearClip : {0.01f, 0.15f, 1.f})
    {
        const float farClip = 4000.f;
        const float range = RS::ComputeLogDepthRange(nearClip, farClip);
        for (float raw : {0.f, 0.125f, 0.5f, 0.9f, 1.f})
        {
            const double reference = nearClip * std::pow(double(farClip) / nearClip, double(raw));
            const float decoded = nearClip * std::exp2(raw * range);
            CHECK(std::abs(decoded - reference) <= 0.000003 * reference);
        }
    }
    CHECK(RS::ComputeLogDepthRange(0.f, 100.f) == 0.f);
    CHECK(RS::ComputeLogDepthRange(1.f, 1.f) == 0.f);
    CHECK(RS::ComputeLogDepthRange(1.f, 0.5f) == 0.f);
    CHECK(RS::ComputeLogDepthRange(1.f, std::numeric_limits<float>::infinity()) == 0.f);
    CHECK(RS::ComputeLogDepthRange(std::numeric_limits<float>::quiet_NaN(), 10.f) == 0.f);
}

TEST(camera_reprojection_removes_translation_only_on_clear_depth)
{
    const double projection[4][4] = {
        {1.25,0,0,0}, {0,2,0,0}, {0.15,-0.23,-1,-1}, {0,0,-0.1,0}
    };
    for (double nearClip : {0.01,0.15,1.0})
    {
        // A rotated camera, a different lens and a translated eye.
        double previous[4][4] = {
            {1.2,0,0,-0.6}, {0,1.8,0,0}, {-0.9,0,-1,-0.8}, {2.1,-0.7,-0.1,0.2}
        };
        RS::PrepareCameraReprojection(previous,projection,nearClip);
        for (double x : {-0.9,0.0,0.75})
            for (double y : {-0.8,0.0,0.95})
                for (double inverseZ : {0.0,0.00025,0.1,1.0 / nearClip})
                {
                    const auto component = [&](int i) {
                        return x * previous[0][i] + y * previous[1][i] + previous[2][i] +
                            nearClip * inverseZ * previous[3][i];
                    };
                    const double u = (x + 0.15) / 1.25;
                    const double v = (y - 0.23) / 2.0;
                    CHECK(std::abs(component(0) - (1.2*u + 0.9 + 2.1*inverseZ)) < 1e-10);
                    CHECK(std::abs(component(1) - (1.8*v - 0.7*inverseZ)) < 1e-10);
                    CHECK(std::abs(component(3) - (0.8 - 0.6*u + 0.2*inverseZ)) < 1e-10);
                }
    }
}

TEST(steady_history_keeps_view_distance_when_clip_planes_change)
{
    constexpr float oldNear = 0.15f;
    const float oldRange = RS::ComputeLogDepthRange(oldNear, 1500.f);
    const auto identity = RS::LogDepthHistory(oldNear,oldRange,oldNear,oldRange);
    CHECK(identity.scale == 1.f && identity.bias == 0.f);
    for (float nearClip : {0.01f, oldNear, 0.5f})
        for (float farClip : {500.f, 1500.f, 4000.f})
        {
            const float range = RS::ComputeLogDepthRange(nearClip, farClip);
            const auto history = RS::LogDepthHistory(oldNear,oldRange,nearClip,range);
            for (float distance : {0.5f, 6.1f, 80.f, 499.f})
            {
                const float previous = std::log2(distance / oldNear) / oldRange;
                const float current = std::log2(distance / nearClip) / range;
                CHECK(std::abs(previous * history.scale + history.bias - current) < 0.000001f);
            }
        }
}

TEST(light_volume_depth_handles_cones_crossing_the_camera)
{
    constexpr float nearClip = 0.05f, farClip = 4500.f;
    const float range = RS::ComputeLogDepthRange(nearClip, farClip);
    // Headlight in the alley. Its apex is in front, the cone extends
    // behind the eye, and the wall has nearly uniform depth around 0.396.
    const auto beam = RS::LightDepthExtent(8.49f, 97.5f);
    CHECK(!beam.CanInterpolate(nearClip, farClip));
    const auto beamBounds = beam.Encoded(nearClip, farClip, range);
    CHECK(beamBounds.first == 0.f && beamBounds.last > 0.396f);

    // Reconstruct an edge from the apex to a vertex behind the eye.
    // The true back face is behind the wall, yet its interpolated depth
    // would fail the GREATER test when the vertex shader uses log(abs(w)).
    const float apex = 8.49f, rear = -35.85f, wall = 0.396f, face = 5.42f;
    const auto clipZ = [&](float w) { return w * std::log2(std::abs(w) / nearClip) / range; };
    const float t = (face - apex) / (rear - apex);
    CHECK(clipZ(face) / face > wall);
    CHECK(((1.f - t) * clipZ(apex) + t * clipZ(rear)) / face < wall);

    const auto lamp = RS::LightDepthExtent(40.f, 12.f);
    CHECK(lamp.CanInterpolate(nearClip, farClip));
    const auto lampBounds = lamp.Encoded(nearClip, farClip, range);
    CHECK(lampBounds.first < std::log2(28.f / nearClip) / range);
    CHECK(lampBounds.last > std::log2(52.f / nearClip) / range);
    const auto distant = RS::LightDepthExtent(farClip - 1.f, 5.f);
    CHECK(!distant.CanInterpolate(nearClip, farClip));
    CHECK(distant.Encoded(nearClip, farClip, range).last == 1.f);
    CHECK(!RS::LightDepthExtent(-5.f, 10.f).CanInterpolate(nearClip, farClip));
    CHECK(!RS::LightDepthExtent(std::numeric_limits<float>::quiet_NaN(), 1.f).CanInterpolate(nearClip, farClip));
}

TEST(temporal_jitter_phases_follow_the_active_width_and_round_up_once)
{
    using RS::JitterPhaseCount;
    CHECK(JitterPhaseCount(0,1280) == 8u);
    CHECK(JitterPhaseCount(1280,0) == 8u);
    CHECK(JitterPhaseCount(1280,1280) == 8u);
    CHECK(JitterPhaseCount(1920,1280) == 8u);
    CHECK(JitterPhaseCount(1280,1920) == 18u);
    CHECK(JitterPhaseCount(853,1280) == 19u);
    CHECK(JitterPhaseCount(854,1280) == 18u);
    CHECK(JitterPhaseCount(640,1280) == 32u);
    CHECK(JitterPhaseCount(640,1920) == 72u);
    CHECK(JitterPhaseCount(1,UINT32_MAX) == UINT32_MAX);
}

TEST(temporal_jitter_cycles_from_one_and_preserves_long_sequences)
{
    CHECK(RS::HaltonSequence(1,0) == 0.f);
    CHECK(RS::HaltonSequence(1,1) == 0.f);
    CHECK(RS::TemporalJitter(10,0).x == 0.f);
    CHECK(RS::TemporalJitter(0,8).x == 0.f);
    CHECK(RS::TemporalJitter(1,8).x == -0.25f);
    CHECK(RS::TemporalJitter(2,8).x == 0.25f);
    CHECK(std::abs(RS::TemporalJitter(0,8).y + 1.f/6.f) < 1e-6f);
    for (unsigned phases : {2u, 8u, 16u, 32u, 72u, 128u, 137u})
        for (unsigned i = 0; i < 2 * phases; ++i)
        {
            const auto offset = RS::TemporalJitter(i, phases);
            const auto expected = RS::HaltonOffset(i % phases + 1u);
            CHECK(std::abs(offset.x - expected.x) < 1e-6f);
            CHECK(std::abs(offset.y - expected.y) < 1e-6f);
        }
}

TEST(temporal_mask_must_exceed_the_local_current_weight_floor)
{
    CHECK(RS::TemporalMaskCanRaiseWeight(0.08f, 2.f, 0.75f));
    CHECK(!RS::TemporalMaskCanRaiseWeight(0.08f, 0.f, 1.f));
    CHECK(!RS::TemporalMaskCanRaiseWeight(0.25f, 64.f, 0.25f));
    CHECK(!RS::TemporalMaskCanRaiseWeight(0.25f, 0.5f, 0.5f));
    CHECK(RS::TemporalMaskCanRaiseWeight(0.25f, 0.51f, 0.5f));
    CHECK(!RS::TemporalMaskCanRaiseWeight(1.f, 64.f, 1.f));
}

TEST(temporal_kernel_matches_normalized_gaussian_across_pixel_phases)
{
    for (float j : {-1.25f, -0.5f, -0.125f, 0.f, 0.375f, 0.5f, 0.75f})
    {
        const auto weights = RS::TemporalWeights(j);
        double total = 0, taps[3]{};
        for (int i = 0; i < 3; ++i)
        {
            const double distance = i - 1.0 - j;
            taps[i] = std::exp(-2.29 * distance * distance);
            total += taps[i];
        }
        for (int i = 0; i < 3; ++i)
            CHECK(std::abs(weights[i] - taps[i] / total) < 1e-6);
    }
    CHECK(RS::TemporalWeights(100.f)[2] == 1.f);
    CHECK(RS::TemporalWeights(-100.f)[0] == 1.f);
    CHECK(RS::TemporalWeights(std::numeric_limits<float>::quiet_NaN())[1] == 1.f);
}

TEST(scene_timing_window_rejects_isolated_stalls_in_any_position)
{
    for (unsigned stall = 0; stall < 30; ++stall)
    {
        RS::TimingWindow window;
        window.Add(0);
        window.Add(150);
        window.Add(std::numeric_limits<double>::quiet_NaN());
        CHECK(window.samples == 0);
        for (unsigned i = 0; i < 30; ++i)
            window.Add(i == stall ? 145 : i == (stall + 1) % 30 ? 1 : 16);
        CHECK(window.samples == 30);
        CHECK(window.Trimmed() == 16);
    }

    RS::TimingWindow sustained;
    sustained.Add(16);
    sustained.Add(24);
    CHECK(sustained.Trimmed() == 0);
    for (int i = 0; i < 28; ++i) sustained.Add(24);
    CHECK(sustained.Trimmed() == 24);
}

TEST(pass_pressure_respects_host_floor_and_charges_only_the_join)
{
    using B = RenderScene::PassBudget;
    B b;
    double stage[18]{};
    stage[2]=7; stage[9]=1; stage[14]=0.5;
    for (unsigned i=0; i<16; ++i) b.Observe(stage,10);
    CHECK(b.Pressure(B::Reflection,0.5f,0.f)>0.5f);
    CHECK(b.Pressure(B::Surface,0.5f,0.f)<0.5f);
    CHECK(b.Pressure(B::Water,0.5f,0.6f)==0.6f);
    CHECK(b.Pressure(B::Volume,0.f,0.f)==0.f);
    CHECK(b.Pressure(B::Reflection,1.f,0.f)==1.f);
    CHECK(b.share[B::Volume]==0.05f);
}

TEST(ray_pressure_trims_load_against_each_submitted_target)
{
    RS::RayPressure pressure;
    pressure.value = 0.5f;
    CHECK(!pressure.Record(0, 10.f));
    CHECK(!pressure.Record(150, 10.f));
    CHECK(!pressure.Record(5, 0.f));
    CHECK(!pressure.Record(5, std::numeric_limits<float>::infinity()));
    CHECK(pressure.load.samples == 0);

    // Neither anomalous ratio is the lowest or highest absolute time.
    // Trimming milliseconds or comparing against the latest target would
    // still push a perfectly on-budget scene into a lower quality tier.
    CHECK(pressure.Record(14, 2.f));
    CHECK(pressure.Record(3, 12.f));
    for (unsigned i = 0; i < 28; ++i)
    {
        const float target = i % 2 ? 2.f : 16.f;
        CHECK(pressure.Record(target, target));
    }
    CHECK(pressure.load.samples == 0 && pressure.value == 0.5f);

    // A real overload still reduces quality after exactly one window.
    for (unsigned i = 0; i < 29; ++i) CHECK(pressure.Record(11, 10.f));
    CHECK(pressure.value == 0.5f);
    CHECK(pressure.Record(11, 10.f));
    CHECK(pressure.value == 0.625f);
    for (unsigned i = 0; i < 30; ++i) CHECK(pressure.Record(9, 10.f));
    CHECK(pressure.value == 0.5625f);
    for (unsigned i = 0; i < 30; ++i) CHECK(pressure.Record(7, 10.f));
    CHECK(pressure.value == 0.4375f);
    for (unsigned i = 0; i < 30; ++i) CHECK(pressure.Record(50, 0.25f));
    CHECK(pressure.value == 0.5625f);
}

TEST(ray_pressure_keeps_quality_but_rejects_delayed_samples_after_a_resize_or_debug_view)
{
    RS::RayPressure pressure;
    pressure.BeginFrame(10.f, true, false);
    const auto full = pressure.generation;
    for (unsigned i = 0; i < 30; ++i) CHECK(pressure.RecordSubmission(12, 10.f, full));
    CHECK(pressure.value == 0.125f);
    pressure.BeginFrame(8.f, false, true);
    CHECK(pressure.RecordSubmission(10, 10.f, full));
    CHECK(pressure.load.samples == 1 && pressure.load.sum == 1.0);

    // Both the scene scale and target changed on the same host update.
    pressure.BeginFrame(7.f, false, false);
    const auto reduced = pressure.generation;
    CHECK(pressure.value == 0.125f && !pressure.load.samples);
    CHECK(!pressure.RecordSubmission(12, 10.f, full));
    CHECK(pressure.RecordSubmission(7, 7.f, reduced));
    pressure.BeginFrame(10.f, false, false);
    CHECK(!pressure.RecordSubmission(12, 10.f, full));
    CHECK(!pressure.RecordSubmission(7, 7.f, reduced));

    // Enter and leave diagnostics at the same extent and target.
    pressure.BeginFrame(10.f, false, false);
    const auto diagnostic = pressure.generation;
    pressure.BeginFrame(10.f, false, false);
    CHECK(!pressure.RecordSubmission(40, 10.f, diagnostic));
    CHECK(pressure.value == 0.125f && !pressure.load.samples);
    const auto resumed = pressure.generation;
    pressure.BeginFrame(10.f, false, true);
    CHECK(pressure.RecordSubmission(11, 10.f, resumed));
    pressure.BeginFrame(0.f, false, true);
    CHECK(pressure.value == 0.f && !pressure.load.samples);
    pressure.BeginFrame(10.f, false, true);
    CHECK(!pressure.RecordSubmission(11, 10.f, resumed));
    pressure.value = 0.5f;
    pressure.BeginFrame(10.f, true, true);
    CHECK(pressure.value == 0.f);
}

TEST(dynamic_inputs_follow_the_live_render_targets_during_mode_changes)
{
    using Budget = RS::ResolutionBudget;
    // The first frame after enabling dynamic resolution can still be full size.
    CHECK(Budget::NeedsDynamicInputs(true, 853, 533, 853, 533));
    CHECK(Budget::NeedsDynamicInputs(true, 640, 400, 853, 533));
    // A pending copy or failed resize can delay restoration by several frames.
    CHECK(Budget::NeedsDynamicInputs(false, 640, 400, 853, 533));
    CHECK(Budget::NeedsDynamicInputs(false, 852, 533, 853, 533));
    CHECK(Budget::NeedsDynamicInputs(false, 853, 532, 853, 533));
    CHECK(!Budget::NeedsDynamicInputs(false, 853, 533, 853, 533));
}

TEST(resize_keeps_only_busy_inputs_and_releases_each_completed_owner_once)
{
    struct Resource
    {
        int refs = 1, polls = 0;
        bool ready = false;
        void AddRef() { ++refs; }
        void Release() { --refs; }
    } motion, depth, scene, gbuffer;
    auto complete = [](Resource* target) { ++target->polls; return target->ready; };
    scene.ready = true;
    std::array<Resource*, 4> inputs{ &motion, &depth, nullptr, &scene };
    RS::RetainPendingCopies(inputs, complete);
    CHECK(motion.refs == 2 && depth.refs == 2 && scene.refs == 1);
    CHECK(!inputs[2] && !inputs[3]);
    motion.Release();
    depth.Release();
    scene.Release();

    Resource* targets[]{ &gbuffer, nullptr };
    gbuffer.ready = motion.ready = true;
    CHECK(RS::CollectResizeTargets(targets, complete));
    CHECK(!RS::CollectResizeTargets(inputs, complete));
    CHECK(gbuffer.refs == 0 && motion.refs == 0 && depth.refs == 1 && scene.refs == 0);
    CHECK(!RS::CollectResizeTargets(inputs, complete));
    CHECK(motion.polls == 2 && depth.polls == 3 && scene.polls == 1);

    // Reset must drop every remaining default-pool reference.
    CHECK(RS::CollectResizeTargets(inputs, [](Resource*) { return true; }));
    CHECK(RS::CollectResizeTargets(inputs, complete));
    CHECK(motion.refs == 0 && depth.refs == 0 && depth.polls == 3);
}

TEST(resolution_budget_preserves_quality_on_reload_and_waits_for_retirement)
{
    RS::ResolutionBudget budget;
    budget.Configure(0.7f, 1.f, false);
    for (int i = 0; i < 4; ++i) budget.Update(1.2, true, true, true);
    CHECK(budget.effectPressure == 1.f && budget.scale == 1.f);
    budget.Update(1.2, true, true, false);
    CHECK(budget.scale == 1.f);
    budget.Update(1.2, true, true, true);
    CHECK(budget.scale == 0.95f);
    budget.Configure(0.7f, 1.f, true);
    budget.Update(0.75, true, true, false);
    CHECK(budget.effectPressure == 1.f && budget.scale == 0.95f);
    budget.Update(0.75, true, true, true);
    CHECK(budget.effectPressure == 1.f && budget.scale == 1.f);
    budget.Update(0.75, true, true, true);
    CHECK(budget.effectPressure == 0.75f && budget.scale == 1.f);
    budget.Configure(0.7f, 0.85f, true);
    CHECK(budget.effectPressure == 0.f && budget.scale == 0.85f);
    for (int i = 0; i < 10; ++i) budget.Update(1.2, false, true, true);
    CHECK(budget.scale == 0.7f);
    budget.Update(1.2, true, true, true);
    budget.Configure(0.7f, 0.85f, true);
    CHECK(budget.scale == 0.7f && budget.effectPressure == 0.25f);
    budget.Reset();
    CHECK(budget.minimum == 0.7f && budget.limit == 0.85f);
    CHECK(budget.scale == 0.85f && budget.effectPressure == 0.f);
    budget.Update(1.2, false, true, true);
    budget.Configure(0.7f, 0.85f, false);
    CHECK(budget.scale == 0.85f);
    budget.Configure(0.9f, 0.2f, true);
    CHECK(budget.minimum == 0.5f && budget.scale == 0.5f);
}

TEST(scene_ray_budget_tracks_sustained_dxr_cost_and_stops_raising_pressure_when_stable)
{
    RS::RayBudget budget;
    budget.Reset(60);
    CHECK(budget.targetMs == 10.f);
    auto step = [&](double sceneMs, bool mayRecover)
    {
        budget.gpu.Add(0.1);
        for (int i = 0; i < 28; ++i) budget.gpu.Add(8);
        budget.gpu.Add(145);
        budget.Update(60,sceneMs,mayRecover);
        CHECK(budget.gpu.samples == 0);
    };
    for (int i = 0; i < 15; ++i) step(24,false);
    CHECK(std::abs(budget.targetMs - 7.2f) < 0.001f);
    CHECK(8.f / budget.targetMs > 1.08f);
    step(16.7,false);
    CHECK(8.f / budget.targetMs < 1.08f && 8.f / budget.targetMs > 0.92f);
    const float stable = budget.targetMs;
    budget.ClearWindow();
    for (int i = 0; i < 10; ++i) step(12,false);
    CHECK(budget.targetMs == stable);
    for (int i = 0; i < 12; ++i) step(15.5,true);
    CHECK(8.f / budget.targetMs < 0.92f);
    for (int i = 0; i < 32; ++i) step(12,true);
    CHECK(std::abs(budget.targetMs - 850.f / 60) < 0.001f);
}

TEST(scene_ray_budget_ignores_invalid_or_sparse_feedback_and_resets_for_fps)
{
    RS::RayBudget budget;
    budget.Reset(120);
    CHECK(budget.targetMs == 5.f);
    for (int i = 0; i < 10; ++i)
    {
        for (int j = 0; j < 14; ++j) budget.gpu.Add(9);
        budget.gpu.Add(0);
        budget.gpu.Add(150);
        budget.gpu.Add(std::numeric_limits<double>::quiet_NaN());
        CHECK(budget.gpu.samples == 14);
        budget.Update(120,14,true);
    }
    CHECK(budget.targetMs == 3.f);
    budget.Reset(30);
    CHECK(budget.targetMs == 12.f);
    budget.Reset(240);
    CHECK(budget.targetMs == 3.f);
    budget.Update(0,12,true);
    CHECK(budget.targetMs == 3.f && !budget.smoothedLoad);
}

TEST(scene_paired_spots_share_native_power_and_skip_dark_apertures)
{
    using DxrReflections::PairedSpot;
    using DxrReflections::WeakerAperture;
    namespace F = RS::LightFlags;
    CHECK(PairedSpot(F::Spot,0.65f,1.f));
    CHECK(PairedSpot(F::Spot | F::MovingSource | F::AsymmetricBeam,0.65f,0.65f));
    CHECK(!PairedSpot(F::Spot,0.f,1.f));
    CHECK(!PairedSpot(F::Spot,0.65f,0.f));
    CHECK(!PairedSpot(F::MovingSource,0.65f,1.f));
    CHECK(!PairedSpot(F::Spot | F::Fill,0.65f,1.f));
    CHECK(!PairedSpot(F::Spot | F::Emergency,0.65f,1.f));
    CHECK(WeakerAperture(1.f,1.f,0.5f) == 0.5f);
    CHECK(WeakerAperture(3.f,1.f,0.5f) == 0.25f);
    CHECK(WeakerAperture(1.f,1.f,0.003f) == 0.f);
    CHECK(WeakerAperture(0.f,0.f,1.f) == 0.f);
    CHECK(WeakerAperture(1.f,0.f,1.f) == 0.f);
    for (unsigned i = 0; i <= 100; ++i)
    {
        const float weak = WeakerAperture(100.f,float(i),0.4f);
        CHECK(weak >= 0.f && weak <= 0.5f);
        CHECK(std::abs(0.4f*weak + 0.4f*(1.f-weak) - 0.4f) < 1e-6f);
    }
}

TEST(scene_light_cell_keys_follow_radiance_consumers_including_water_only_views)
{
    using DxrReflections::NeedsLightingKeys;
    namespace F = RS::ReflectionFlags;
    namespace W = RS::WaterFlags;
    CHECK(NeedsLightingKeys(0u,false,W::Reflection,1.f));
    CHECK(W::Reflects(W::Reflection | W::Refraction,0.5f));
    CHECK(!W::Reflects(W::Shadow | W::Caustics | W::Refraction,1.f));
    CHECK(!W::Reflects(W::Reflection,0.f));
    CHECK(!W::Reflects(W::GuideOnly,1.f));
    CHECK(!NeedsLightingKeys(0u,false,W::Reflection,0.f));
    CHECK(!NeedsLightingKeys(F::Adaptive | F::SunShadows,false,W::Shadow | W::Refraction | W::Caustics,1.f));
    CHECK(!NeedsLightingKeys(F::LocalShadows | F::AmbientOcclusion | F::Fog,false,0u,0.f));
    CHECK(NeedsLightingKeys(0u,true,0u,0.f));
    for (auto flag : {F::Reflections,F::DiffuseGI,F::Probes})
        CHECK(NeedsLightingKeys(flag,false,0u,0.f));
}

TEST(scene_lighting_epoch_tracks_sky_interior_and_effective_inputs)
{
    using DxrReflections::LightingEpoch;
    namespace F = RS::ReflectionFlags;
    auto frame = std::make_unique<RS::FrameData>();
    const auto initial = LightingEpoch(*frame,F::DiffuseGI,0u);
    CHECK(LightingEpoch(*frame,F::DiffuseGI,0u,true) != initial);
    frame->Fx.AmbientWeights()[1] = 0.5f;
    CHECK(LightingEpoch(*frame,F::DiffuseGI,0u) != initial);
    frame->Fx.AmbientWeights()[1] = 0.f;
    frame->FrameIndex++;
    frame->EyePosition[0] = 4.f;
    frame->SkyHorizonColor[0] = 0.01f;
    CHECK(LightingEpoch(*frame,F::DiffuseGI | F::HistoryValid | F::Profile,0u) == initial);
    frame->SkyHorizonColor[0] = 0.5f;
    CHECK(LightingEpoch(*frame,F::DiffuseGI,0u) != initial);
    frame->SkyHorizonColor[0] = 0.f;
    frame->SkyZenithColor[2] = 0.75f;
    CHECK(LightingEpoch(*frame,F::DiffuseGI,0u) != initial);
    frame->SkyZenithColor[2] = 0.f;
    frame->InteriorFactor = 1.f;
    CHECK(LightingEpoch(*frame,F::DiffuseGI,0u) != initial);
    frame->InteriorFactor = 0.f;
    CHECK(LightingEpoch(*frame,F::DiffuseGI | F::Probes,0u) != initial);
    CHECK(LightingEpoch(*frame,F::DiffuseGI | F::Emissive,0u) != initial);
    CHECK(LightingEpoch(*frame,F::DiffuseGI | F::HasGlassSceneColor,0u) != initial);
    CHECK(LightingEpoch(*frame,F::DiffuseGI,1u) != initial);
}

TEST(scene_lighting_epoch_tracks_active_reflection_hemisphere_and_sun_terms)
{
    auto frame = std::make_unique<RS::FrameData>();
    auto& paint = frame->Fx.Paint;
    const auto epoch = [&] { return DxrReflections::LightingEpoch(*frame,RS::ReflectionFlags::Reflections,0u); };
    const auto fallback = epoch();
    paint.Ambient[0] = 0.25f;
    CHECK(epoch() == fallback);
    paint.Valid = 1.f;
    const auto native = epoch();
    CHECK(native != fallback);
    // Same blended ambient at 15% hemisphere weight, different light on a wall.
    paint.Ambient[0] -= 0.075f;
    paint.Hemisphere[0] += 0.5f;
    CHECK(epoch() != native);
    const auto night = epoch();
    paint.DiffuseScale = paint.SpecularScale = 1.f;
    CHECK(epoch() == night);
    frame->SunIntensity = 1.f;
    const auto daylight = epoch();
    paint.DiffuseBias = -1.f / 3.f;
    CHECK(epoch() != daylight);
    const auto legacy = epoch();
    paint.Gain = 0.5f;
    CHECK(epoch() == legacy);
    paint.SunGGX = 1.f;
    const auto ggx = epoch();
    CHECK(ggx != legacy);
    paint.Gain = 0.75f;
    CHECK(epoch() != ggx);
}

TEST(scene_geometry_history_covers_the_last_metres_of_diffuse_rays)
{
    using namespace DxrReflections;
    uint32_t keys[256]{};
    // A receiver just left of x=24 can hit the far side of the old
    // 12 m padding, including the bias of a ray starting along the normal.
    AddCasterCells(keys,40.0625f,18.f,45.f,19.f,1u);
    CHECK(keys[0] == 1u && keys[1] == 1u && keys[2] == 1u && keys[3] == 0u);
    AddCasterCells(keys,40.25f,18.f,40.25f,18.f,2u);
    CHECK(keys[0] == 1u && keys[1] == 3u && keys[2] == 3u);
    // Include casters beyond either grid edge only while within reach.
    AddCasterCells(keys,-16.f,0.f,-16.f,0.f,4u);
    AddCasterCells(keys,400.f,383.f,400.f,383.f,8u);
    CHECK(keys[0] == 5u && keys[255] == 8u);
    AddCasterCells(keys,-20.f,0.f,-17.f,1.f,16u);
    AddCasterCells(keys,401.f,380.f,410.f,384.f,32u);
    CHECK(keys[0] == 5u && keys[255] == 8u);
    AddCasterCells(keys,-1e20f,-1e20f,1e20f,1e20f,64u);
    for (auto key : keys) CHECK(key >= 64u && key < 80u);
}

TEST(probe_geometry_keys_cover_full_rays_and_scroll_with_the_world_grid)
{
    using namespace DxrReflections;
    static_assert(ProbeRayReach == 32.f && ProbeGeometryStep == 8.f && ProbeGeometryInset == 128.f);
    uint32_t probes[256]{}, surfaces[256]{};
    // The last probe in the x=192..216 lighting tile sits at x=212.
    // It can see x=244 even though a diffuse receiver in that tile cannot.
    AddCasterCells<true>(probes,244.f,196.f,245.f,197.f,1u);
    AddCasterCells(surfaces,244.f,196.f,245.f,197.f,1u);
    CHECK(probes[8*16+10] == 1u && probes[8*16+9] == 0u);
    CHECK(surfaces[8*16+8] == 0u);
    AddCasterCells<true>(probes,244.125f,196.f,245.f,197.f,2u);
    AddCasterCells<true>(probes,236.f,220.f,237.f,221.f,4u);
    CHECK(probes[8*16+10] == 1u);
    CHECK(probes[8*16+11] == 7u);

    // A scroll of +24 m in X and -24 m in Y preserves all overlapping tags.
    uint32_t before[256]{}, after[256]{};
    AddCasterCells<true>(before,180.f,182.f,211.f,199.f,8u);
    AddCasterCells<true>(after,156.f,206.f,187.f,223.f,8u);
    for (int y = 0; y < 13; ++y)
        for (int x = 3; x < 16; ++x)
            CHECK(before[y*16+x] == after[(y+3)*16+x-3]);
}

TEST(scene_moving_bounds_follow_the_resident_pose_and_expire_with_the_packet)
{
    struct Mesh
    {
        mutable unsigned calls = 0;
        float length = 7.f;
        bool LocalBounds(float (&out)[2][3]) const
        {
            ++calls;
            if (length < 0.f) return false;
            out[0][0] = out[0][1] = out[0][2] = -1.f;
            out[1][0] = out[1][2] = 1.f;
            out[1][1] = length;
            return true;
        }
    } mesh;
    DxrScene::DescriptorMeshes<Mesh> meshes;
    const float transform[3][4] = {{0,-1,0,45},{1,0,0,12},{0,0,1,0}};
    auto packet = [&](Mesh* resident) {
        meshes.BeginPacket(1);
        meshes.Get(0,[&](uint32_t) { return resident; });
        return meshes.MovingBounds(0,transform);
    };
    CHECK(!packet(nullptr) && mesh.calls == 0);
    const auto* box = packet(&mesh);
    CHECK(box && box->valid && box->lo[0] < 38.f && box->hi[0] > 46.f);
    CHECK(meshes.MovingBounds(0,transform) == box && mesh.calls == 1);
    // The pivot at x=45 is beyond reach of the first cell. The rotated
    // model extends into reach until its next pose retracts the long end.
    uint32_t keys[256]{};
    auto stamp = [&] {
        if (box && box->valid)
            DxrReflections::AddCasterCells(keys,box->lo[0],box->lo[1],box->hi[0],box->hi[1],1u);
    };
    stamp();
    CHECK(keys[0] == 1u);
    mesh.length = 1.f;
    box = packet(&mesh);
    CHECK(box && box->valid && mesh.calls == 2);
    stamp();
    CHECK(keys[0] == 1u && keys[1] == 2u);
    mesh.length = -1.f;
    box = packet(&mesh);
    CHECK(box && !box->valid);
    CHECK(meshes.MovingBounds(0,transform) == box && mesh.calls == 3);
}

TEST(scene_moving_light_history_tracks_materials_and_reused_texture_slots)
{
    using namespace DxrReflections;
    RS::Instance object{};
    object.Flags = RS::InstanceFlags::DynamicRigid;
    object.Id = 42;
    object.DiffuseTextureSlot = 1;
    object.MaterialSlots = 2u | (3u << 16);
    object.Layers = 4u | (5u << 16);
    object.Damage = 6u | (1u << 16);
    uint32_t versions[6]{};
    auto key = [&] {
        return CasterTextureKey(MovingCasterKey(object),object,[&](uint32_t i) {
            CHECK(i < 6);
            return i < 6 ? versions[i] : 0u;
        });
    };
    const auto initial = key();
    object.SetCameraVisible(false);
    object.SetCameraAlbedo(true);
    object.WaterZ = 10.f;
    object.Contact = 1;
    ++versions[5]; // Rigid metadata stores Owner in place of Damage.
    CHECK(key() == initial);
    object.AlbedoRgb8 |= 0x112233u;
    CHECK(key() != initial);
    for (unsigned i=0; i<5; ++i)
    {
        const auto before = key();
        ++versions[i];
        CHECK(key() != before);
    }
    object.Flags = RS::InstanceFlags::DynamicSkinned | RS::InstanceFlags::Emissive;
    const auto emitter = key();
    ++versions[1];
    ++versions[2]; // Emission band and draw row are not texture handles.
    CHECK(key() == emitter);
    ++versions[5];
    CHECK(key() != emitter);
    object.Flags |= RS::InstanceFlags::ControlledEmitter | (1u << 24);
    const auto controlled = key();
    object.Flags += 1u << 24;
    object.MaterialSlots += 1u << 16;
    CHECK(key() == controlled);
    object.DiffuseTextureSlot = RS::MaxTextureSlots + 1u;
    CHECK(key() != controlled);
}

TEST(probe_geometry_survives_opaque_uploads_but_tracks_coverage_and_placement)
{
    using namespace DxrReflections;
    RS::Instance object{};
    object.Flags = RS::InstanceFlags::StaticArchitecture;
    object.DiffuseTextureSlot = 1;
    auto keys = [&](bool nonOpaque, uint32_t version) {
        return StaticCasterRevisions(object,nonOpaque,[&](uint32_t slot) {
            CHECK(slot == 0u);
            return version;
        });
    };
    const auto old = keys(false,0);
    const auto uploaded = keys(false,1);
    CHECK(old.geometry == uploaded.geometry);
    CHECK(old.lighting != uploaded.lighting);
    CHECK(keys(true,0).geometry != keys(true,1).geometry);
    object.Transform[0][3] = 0.125f;
    CHECK(keys(false,1).geometry != uploaded.geometry);
    object.Surface = RS::SurfaceFlags::LodTransition;
    CHECK(keys(false,0).geometry != keys(false,1).geometry);
    object.Surface = 0;
    for (auto pane : {RS::InstanceFlags::ThinGlass,RS::InstanceFlags::ThinTransmissive})
    {
        object.Flags = pane;
        CHECK(keys(false,0).geometry != keys(false,1).geometry);
    }
}

TEST(scene_lighting_keys_distinguish_half_turns_and_preserve_motion_quantization)
{
    using namespace DxrReflections;
    RS::Instance object{};
    object.Transform[0][0] = object.Transform[1][1] = object.Transform[2][2] = 1.f;
    const auto fixed = StaticCasterKey(object);
    const auto moving = MovingCasterKey(object);
    object.Transform[0][3] = 0.125f;
    CHECK(MovingCasterKey(object) == moving);
    CHECK(StaticCasterKey(object) != fixed);
    object.Transform[0][3] = 0.25f;
    CHECK(MovingCasterKey(object) != moving);
    object.Transform[0][3] = 0.f;
    object.Transform[0][0] = object.Transform[1][1] = -1.f;
    CHECK(MovingCasterKey(object) != moving);
    CHECK(StaticCasterKey(object) != fixed);

    RS::WindowEmitter pane{};
    pane.Axis[0] = 3.f;
    pane.Axis[1] = 4.f;
    const auto forward = WindowCellKey(pane);
    pane.Axis[0] = -3.f;
    pane.Axis[1] = -4.f;
    CHECK(WindowCellKey(pane) != forward);
}

TEST(scene_light_cell_keys_track_shape_and_window_emission)
{
    using DxrReflections::LightCellKey;
    using DxrReflections::WindowCellKey;
    namespace F = RS::LightFlags;
    RS::Light lamp{};
    lamp.InverseRadius = 1.f/40.f;
    const auto nearKey = LightCellKey(lamp);
    lamp.InverseRadius = 1.f/80.f;
    const auto farKey = LightCellKey(lamp);
    CHECK(nearKey != farKey);
    lamp.Flags |= F::Volume(0.5f,1.f);
    lamp.Pad[1] = 3.f;
    CHECK(LightCellKey(lamp) == farKey);
    lamp.Pad[0] = -0.5f;
    CHECK(LightCellKey(lamp) != farKey);
    lamp.Pad[0] = 1234.f;
    CHECK(LightCellKey(lamp) == farKey);
    lamp.Flags = F::Window | F::Fill;
    lamp.Pad[0] = 0.1f;
    const auto low = LightCellKey(lamp);
    lamp.Pad[0] = 0.15f;
    CHECK(LightCellKey(lamp) != low);
    const auto linked = LightCellKey(lamp);
    lamp.Pad[1] = 0.f;
    CHECK(LightCellKey(lamp) != linked);

    RS::WindowEmitter pane{};
    pane.TextureSlot = 1;
    const auto dark = WindowCellKey(pane);
    pane.Strength = 1.f;
    CHECK(WindowCellKey(pane) != dark);
    const auto lit = WindowCellKey(pane);
    pane.AcrossUV = 0x3c00u;
    CHECK(WindowCellKey(pane) != lit);
}

TEST(scene_light_tree_reduces_the_same_power_and_reach_as_a_full_scan)
{
    using DxrReflections::LightTree;
    namespace F = RS::LightFlags;
    RS::Light lamps[256]{};
    uint32_t masks[256][8]{};
    masks[0][0] = masks[255][0] = 0xffffffffu;
    masks[0][1] = 0xffffu;
    masks[255][1] = 0x1ffffu;
    for (unsigned i = 0; i < 256; ++i)
    {
        auto& lamp = lamps[i];
        lamp.Position[0] = float(i % 11);
        lamp.Position[1] = float(i % 7);
        lamp.Position[2] = float(i % 5);
        lamp.Flags = F::Volume(0.5f,float(i % 3)) | (i % 2 ? F::Spot : 0u);
        lamp.HalfSpacing = i % 2 ? 0.75f : 0.f;
        lamp.Color[i % 3] = float(i % 13);
        lamp.InverseRadius = float(1u + i % 23) / 32.f;
    }
    LightTree tree{};
    for (unsigned count : {64u,65u,127u,255u,256u})
    {
        tree.Build(lamps,count,masks);
        CHECK(tree.dense[0] == 0u && tree.dense[7] == 0x80000000u);
        bool seen[256]{};
        for (unsigned i = 0; i < count; ++i)
        {
            CHECK(tree.ids[i] < count && !seen[tree.ids[i]]);
            seen[tree.ids[i]] = true;
        }
        for (unsigned level = 1; level <= 64; level *= 2)
            for (unsigned k = 0; k < level; ++k)
            {
                const auto& node = tree.nodes[level + k];
                float power = 0.f, inverseRadius = 1e20f;
                for (unsigned j = k * count / level; j < (k + 1) * count / level; ++j)
                {
                    const auto& lamp = lamps[tree.ids[j]];
                    for (float channel : lamp.Color)
                        power = (std::max)(power,channel * (1.f + F::VolumeGain(lamp.Flags)));
                    inverseRadius = (std::min)(inverseRadius,lamp.InverseRadius);
                    CHECK(node.lo[0] <= lamp.Position[0] - lamp.HalfSpacing);
                    CHECK(node.hi[0] >= lamp.Position[0] + lamp.HalfSpacing);
                }
                CHECK(node.power == power && node.inverseRadius == inverseRadius);
            }
    }
    masks[255][1] = 0u;
    for (auto& lamp : lamps)
        for (auto& channel : lamp.Color) channel = 0.f;
    tree.Build(lamps,64,masks);
    CHECK(tree.dense[7] == 0u && tree.nodes[1].power == 0.f);

    // At lx=0, ly=-0.05 both lobes contribute with an open cutoff.
    // A competing light just above unit power must not prune this beam.
    static_assert(DxrReflections::LightFlagAsymmetricBeam == F::AsymmetricBeam);
    auto& beam = lamps[0];
    beam.Flags = F::Spot | F::AsymmetricBeam | F::Volume(0.5f,1.f);
    beam.Direction[0] = 1.f;
    beam.Color[0] = 1.f;
    const float peak = DxrReflections::BeamWeight(1.f,2.f * std::exp(-18.f * 0.12f * 0.12f));
    CHECK(peak > 1.1f);
    tree.Build(lamps,64,masks);
    for (unsigned leaf = 0; leaf < 64; ++leaf)
        if (tree.ids[leaf] == 0u)
            for (unsigned node = 64 + leaf; node; node /= 2)
                CHECK(tree.nodes[node].power >= peak * (1.f + F::VolumeGain(beam.Flags)));
}

TEST(scene_light_grid_tracks_membership_separately_from_radiance)
{
    using namespace DxrReflections;
    namespace F = RS::LightFlags;
    RS::Light lamps[64]{};
    auto& lamp = lamps[63];
    lamp.InverseRadius = 0.1f;
    lamp.Color[0] = 1.f;
    auto dense = [&] { return LightGridKey(lamps,64,0,0,true); };
    const auto lit = dense();
    const auto radiance = LightCellKey(lamp);
    lamp.Color[0] = 0.f;
    lamp.Color[2] = 2.f;
    lamp.Flags = F::Volume(0.5f,1.f);
    CHECK(dense() == lit);
    CHECK(LightCellKey(lamp) != radiance);
    const auto legacy = LightGridKey(lamps,64,0,DisableSparseLights,true);
    CHECK(legacy != lit);
    lamp.Color[2] = 0.f;
    CHECK(dense() != lit);
    CHECK(LightGridKey(lamps,64,0,DisableSparseLights,true) == legacy);
    lamp.Color[0] = 1.f;
    lamp.Direction[0] = 1.f;
    CHECK(dense() == lit);
    lamp.Flags |= F::Emergency;
    CHECK(dense() != lit);
    lamp.Flags = F::Spot;
    const auto spot = dense();
    CHECK(spot != lit);
    lamp.Direction[0] = -1.f;
    CHECK(dense() != spot);
    lamp.Direction[0] = 1.f;
    lamp.OuterCos = 0.7f;
    CHECK(dense() != spot);
    lamp.OuterCos = 0.f;
    lamp.HalfSpacing = 0.75f;
    CHECK(dense() != spot);
    lamp.HalfSpacing = 0.f;
    lamp.Position[1] = 0.001f;
    CHECK(dense() != spot);
    lamp.Position[1] = 0.f;
    CHECK(LightGridKey(lamps,64,DisableClusterCulling,0,true) != spot);
    CHECK(LightGridKey(lamps,64,DisableWorldBlockers,0,true) != spot);
    CHECK(LightGridKey(lamps,64,0,0,true,true) != spot);
    lamp.Flags |= F::Fill;
    const auto broad = dense();
    lamp.Pad[0] = 1.25f;
    const auto cone = dense();
    const auto fillKey = LightCellKey(lamp);
    CHECK(cone != broad);
    lamp.Pad[0] = 1.5f;
    CHECK(dense() == cone);
    CHECK(LightCellKey(lamp) != fillKey);
}

TEST(scene_light_grid_ignores_direction_only_when_cluster_tests_do_not_use_it)
{
    using namespace DxrReflections;
    namespace F = RS::LightFlags;
    RS::Light lamp{};
    lamp.InverseRadius = 0.1f;
    auto key = [&](unsigned quality = 0u) { return LightGridKey(&lamp,1,quality,0,false); };
    lamp.Flags = F::Spot;
    lamp.Direction[0] = 1.f;
    const auto spot = key(), unculled = key(DisableClusterCulling);
    lamp.Flags |= F::Lamp | F::Cinematic | F::AsymmetricBeam;
    CHECK(key() == spot);
    lamp.Direction[0] = -1.f;
    CHECK(key() != spot);
    CHECK(key(DisableClusterCulling) == unculled);
    lamp.OuterCos = -0.5f;
    const auto wide = key();
    const auto lighting = LightCellKey(lamp);
    lamp.Direction[0] = 1.f;
    CHECK(key() == wide && LightCellKey(lamp) != lighting);
    CHECK(wide != spot);
    lamp.OuterCos = 0.5f;
    lamp.Flags = F::Fill | F::Spot;
    const auto broad = key();
    lamp.Direction[0] = -1.f;
    CHECK(key() == broad);
    lamp.Pad[0] = 1.25f;
    const auto directional = key();
    CHECK(directional != broad);
    lamp.Direction[0] = 1.f;
    CHECK(key() != directional);
}

TEST(scene_light_cluster_height_keeps_both_grids_stable_within_a_metre)
{
    using DxrReflections::ClusterHeight;
    for (float base : {-100.f,-1.f,0.f,10.f,125.f})
    {
        const float anchor = ClusterHeight(base);
        CHECK(anchor == base + 0.5f);
        CHECK(ClusterHeight(base - 0.01f) == anchor - 1.f);
        CHECK(ClusterHeight(base + 0.99f) == anchor);
        CHECK(ClusterHeight(base + 1.f) == anchor + 1.f);
    }
}

TEST(scene_water_tile_timings_separate_empty_dispatches)
{
    DxrReflections::WaterTileStats stats{};
    stats.Record(0,0.125);
    CHECK(stats.MeanWetMs() == 0.0 && stats.MeanTiles() == 0.0);
    stats.Record(1,0.25);
    stats.Record(0,0.375);
    stats.Record(32,1.25);
    CHECK(stats.wet == 2 && stats.dry == 2);
    CHECK(stats.MeanTiles() == 16.5 && stats.MeanWetMs() == 0.75 && stats.MeanDryMs() == 0.25);
    stats = {};
    CHECK(stats.MeanDryMs() == 0.0 && stats.MeanWetMs() == 0.0);
}

TEST(scene_light_grid_reports_height_only_when_the_light_key_is_stable)
{
    using namespace DxrReflections;
    CHECK(PlanLightGrid(false,5,5,1.f,1.f) == GridWork::Reset);
    CHECK(PlanLightGrid(true,0,0,1.f,1.f) == GridWork::Reset);
    CHECK(PlanLightGrid(true,5,4,1.f,2.f) == GridWork::Changed);
    CHECK(PlanLightGrid(true,5,5,1.f,2.f) == GridWork::Height);
    CHECK(PlanLightGrid(true,5,5,1.f,1.f) == GridWork::Reuse);
    CHECK(PlanLightGrid(true,5,5,1.f,1.5f) == GridWork::ReuseBand);
    LightGridStats stats{};
    for (auto work : {GridWork::Off,GridWork::Reset,GridWork::Changed,GridWork::Height,
                      GridWork::Reuse,GridWork::ReuseBand})
        stats.Record(work);
    CHECK(stats.Builds() == 3 && stats.reused == 2 && stats.band == 1);
}

TEST(scene_directional_fills_clip_the_back_of_the_cone_and_grazing_surfaces)
{
    using namespace DxrReflections;
    namespace L = RS::LightFlags;
    constexpr auto spotFill = L::Spot | L::Fill;
    CHECK(UsesSpotCone(L::Spot,0.f));
    CHECK(UsesSpotCone(spotFill,1.5f));
    CHECK(!UsesSpotCone(spotFill,0.f));
    CHECK(!UsesSpotCone(spotFill | L::WrappedFill,1.25f));
    CHECK(!UsesSpotCone(L::Window | L::Fill,1.5f));
    // Two upward PS15 fills in the night capture have an 89 degree half-angle.
    constexpr float outer = 0.0174524f;
    CHECK(SpotConeWeight(-1.f,outer,1.f) == 0.f);
    CHECK(SpotConeWeight(outer,outer,1.f) == 0.f);
    CHECK(SpotConeWeight(1.f,outer,1.f) == 1.f);
    CHECK(std::abs(SpotConeWeight(0.5f,outer,1.f) - 0.49112f) < 0.0001f);
    CHECK(SpotConeWeight(0.8f,0.8f,0.8f) == 0.f);
    CHECK(ClippedFillWeight(1.f,1.f,1.5f) == 1.f);
    CHECK(ClippedFillWeight(1.f,0.25f,1.5f) == 0.f);
    CHECK(ClippedFillWeight(1.f,0.25f,1.25f) == 0.0625f);
    CHECK(ClippedFillWeight(0.75f,0.5f,1.5f) == 0.0859375f);
    CHECK(ClippedFillWeight(0.5f,1.f,1.5f) == 0.f);
}

TEST(scene_quartic_direct_lights_keep_the_native_range_and_exclude_fills)
{
    using namespace DxrReflections;
    namespace L = RS::LightFlags;
    const float cutoff = 1.f - std::sqrt(std::sqrt(0.1f));
    for (uint32_t kind : {0u,L::Spot})
    {
        RS::Light lamp{};
        lamp.InverseRadius = 1.f/40.f;
        lamp.Flags = kind;
        const LightBounds bounds(lamp,true,true);
        const float reach = 40.f * std::sqrt(cutoff);
        CHECK(bounds.reach > reach && bounds.reach < reach + 0.1f);
        CHECK(LightRangeSquared(kind,true,true) > cutoff);
        CHECK(InApertureRange(kind,0.57f,true));
        CHECK(!InApertureRange(kind,0.56f,true));
        CHECK(DirectRangeWeight(kind,0.57f,true) > 0.f);
        CHECK(DirectRangeWeight(kind,0.56f,true) == 0.f);
        CHECK(std::abs(DirectRangeWeight(kind,1.f,true) - 1.f) < 1e-6f);
        CHECK(std::abs(DirectRangeWeight(kind,0.75f,true) - 0.24045139f) < 1e-6f);
    }
    CHECK(DirectRangeWeight(0u,0.75f,false) == 0.5625f);
    CHECK(DirectRangeWeight(L::Spot,0.75f,false) == 0.34375f);
    CHECK(DirectRangeWeight(L::Fill | L::WrappedFill,0.75f,true) == 0.5625f);
    CHECK(DirectRangeWeight(L::Fill | L::Spot,0.75f,true) == 0.34375f);
}

TEST(scene_emitter_cells_keep_reachable_corners_and_exclude_unreachable_edges)
{
    using namespace DxrReflections;
    const float grid[] = {-1024.f,432.f};
    auto verify = [&]<int width, int step>(float inset)
    {
        for (float radius : {0.5f,-0.5f,4.f,-8.f})
            for (float x : {-18.f,0.f,8.f,24.f,83.5f,127.f,255.f,384.f})
            {
                const float source[] = {grid[0]+inset+x,grid[1]+inset+96.f};
                bool visited[width*width]{};
                VisitEmitterCells<width,step>(source,grid,radius,[&](int cell, float d2) {
                    CHECK(cell >= 0 && cell < width*width);
                    if (cell < 0 || cell >= width*width) return;
                    CHECK(!visited[cell]);
                    visited[cell] = true;
                    const float dx = x - (cell%width+0.5f)*step;
                    const float dy = 96.f - (cell/width+0.5f)*step;
                    CHECK(d2 == dx*dx + dy*dy);
                });
                const float reach = EmitterReach + std::abs(radius);
                for (int i = 0; i < width*width; ++i)
                {
                    const float left = float(i%width*step), top = float(i/width*step);
                    const float dx = x - std::clamp(x,left,left+step);
                    const float dy = 96.f - std::clamp(96.f,top,top+step);
                    const float distance = std::sqrt(dx*dx + dy*dy);
                    if (distance <= reach+0.1f) CHECK(visited[i]);
                    if (distance > reach+0.13f) CHECK(!visited[i]);
                }
            }
    };
    verify.operator()<32,8>(64.f);
    verify.operator()<16,24>(0.f);
    // The old half-diagonal expansion accepted a 21 m centre distance
    // for a 16.5 m source even though the closest receiver is 17 m away.
    CHECK(!TouchesLightCell(21.f,0.f,4.f,16.625f));
    CHECK(TouchesLightCell(20.5f,0.f,4.f,16.625f));
}

TEST(scene_light_mask_bounds_preserve_spot_pairs_and_reject_unlit_corners)
{
    using DxrReflections::LightBounds;
    RS::Light lamp{};
    lamp.InverseRadius = 1.f/40.f;
    lamp.HalfSpacing = 0.7f;
    const LightBounds point(lamp);
    CHECK(point.offset == 0.f && point.TouchesCell(52.f,0.f));
    CHECK(!point.TouchesCell(50.f,50.f));
    lamp.Flags = RS::LightFlags::Spot;
    const LightBounds pair(lamp);
    const float cutoff = 40.f*std::sqrt(1.f-std::sqrt(1.f/3.f));
    CHECK(pair.reach > cutoff && pair.reach < cutoff+0.1f);
    CHECK(pair.TouchesCell(12.f+cutoff+0.7f,0.f));
    CHECK(!pair.TouchesCell(12.f+cutoff+1.f,0.f));
    CHECK(!pair.TouchesCell(35.f,35.f));
    for (int k = 0; k < 360; ++k)
    {
        const float angle = k * (3.14159265f/180.f);
        const float x = (cutoff+lamp.HalfSpacing)*std::cos(angle);
        const float y = (cutoff+lamp.HalfSpacing)*std::sin(angle);
        CHECK(pair.TouchesCell(x+std::copysign(12.f,x),y+std::copysign(12.f,y)));
    }
    lamp.HalfSpacing = 0.f;
    CHECK(!LightBounds(lamp).TouchesCell(-12.f-cutoff-0.7f,0.f));
}

TEST(scene_light_bounds_keep_wrapped_fills_and_separate_window_visibility)
{
    using namespace DxrReflections;
    namespace L = RS::LightFlags;
    RS::Light lamp{};
    lamp.InverseRadius = 1.f / 40.f;
    lamp.Flags = L::Fill;
    const float cutoff = 40.f * std::sqrt(1.f - std::sqrt(1.f / 3.f));
    const LightBounds ordinary(lamp);
    CHECK(ordinary.reach > cutoff && ordinary.reach < cutoff + 0.1f);
    CHECK(!ordinary.TouchesCell(12.f + 30.f, 0.f));
    CHECK(LightBounds(lamp, false).TouchesCell(12.f + 30.f, 0.f));
    for (auto bit : {L::WrappedFill, L::Window, L::OutdoorFill})
    {
        lamp.Flags = L::Fill | bit;
        CHECK(LightBounds(lamp).TouchesCell(12.f + 40.f, 0.f));
    }
    CHECK(!InApertureRange(L::Spot, 0.57f));
    CHECK(InApertureRange(L::Spot, std::sqrt(1.f / 3.f)));
    CHECK(InApertureRange(0u, 0.01f));
    CHECK(!InApertureRange(0u, 0.f));
}

TEST(scene_light_words_match_coarse_masks_and_fog_intersections)
{
    using namespace DxrReflections;
    for (unsigned count : {0u,1u,32u,33u,63u,64u,65u,255u,256u})
    {
        const auto unbounded = AllLightWords(count);
        for (unsigned w = 0; w <= 8; ++w)
            CHECK(((unbounded >> w) & 1u) == unsigned(32u * w < count));
        LightCellWords all{}, fog{};
        uint32_t masks[256][8]{}, direct[8]{};
        for (unsigned i = 0; i < count; ++i)
        {
            const bool fill = i % 3u == 0u;
            const auto bit = 1u << (i % 32u);
            if (!fill) direct[i / 32u] |= bit;
            for (unsigned cell : {i, 255u, (i * 13u) & 255u})
            {
                masks[cell][i / 32u] |= bit;
                all.Add(cell,i);
                if (!fill) fog.Add(cell,i);
            }
        }
        for (unsigned cell = 0; cell < 256; ++cell)
        {
            const auto scalar = 4u * (cell >> 4u) + ((cell >> 2u) & 3u);
            const auto words = UnpackLightWords(all.packed[scalar],cell);
            const auto fogWords = UnpackLightWords(fog.packed[scalar],cell);
            for (unsigned w = 0; w < 8; ++w)
            {
                CHECK(((words >> w) & 1u) == unsigned(masks[cell][w] != 0));
                CHECK(((fogWords >> w) & 1u) == unsigned((masks[cell][w] & direct[w]) != 0));
            }
        }
    }
}

TEST(scene_primary_cells_follow_submission_order_and_drop_stale_coverage)
{
    namespace F = RS::LightFlags;
    RS::Light lamps[RS::MaxLights]{};
    uint32_t order[RS::MaxLights]{}, cells[256][8]{};
    for (unsigned i=0; i<RS::MaxLights; ++i) order[i]=RS::MaxLights-1-i;
    lamps[0].Flags = F::Emergency;
    lamps[1].Flags = F::Fill;
    lamps[32].Flags = F::Fill | F::Window;
    cells[0][0] = 3u;
    cells[31][1] = 1u;
    cells[128][0] = 4u;
    cells[255][7] = 1u << 31u;
    DxrReflections::ShadowLightMasks masks;
    masks.Build(lamps,RS::MaxLights,order,cells);
    CHECK(masks.occupied[0] == 0x80000000u);
    CHECK(masks.occupied[4] == 1u);
    CHECK(masks.occupied[7] == 0x80000000u);
    masks.Build(lamps,32,nullptr,cells);
    CHECK(!masks.occupied[0] && masks.occupied[4] == 1u && !masks.occupied[7]);
    masks.Build(lamps,0,nullptr,cells);
    for (auto bits : masks.occupied) CHECK(!bits);
}

TEST(scene_cluster_keeps_fills_for_secondary_hits_and_windows_for_primary_shadows)
{
    namespace F = RS::LightFlags;
    using DxrReflections::ClusterWordFlags;
    using DxrReflections::ClusterWords;
    RS::Light lights[RS::MaxLights]{};
    uint32_t order[RS::MaxLights]{};
    for (unsigned i = 0; i < RS::MaxLights; ++i)
    {
        order[i] = RS::MaxLights - 1 - i;
        lights[i].Flags = F::Fill;
    }
    for (unsigned base = 0; base < RS::MaxLights; base += 32)
    {
        lights[base].Flags |= F::Window;
        lights[base+1].Flags |= F::OutdoorFill;
        lights[base+2].Flags = F::Emergency | F::Window;
        lights[base+31].Flags = F::Spot;
    }
    DxrReflections::ShadowLightMasks masks{};
    masks.Build(lights,RS::MaxLights,order);
    for (unsigned word = 0; word < 8; ++word)
    {
        CHECK(masks.sparse[word] == 0x80000003u);
        CHECK(masks.dense[word] == 0xc0000001u);
        const auto mask = 1u << word;
        unsigned header = 0x80000000u | ClusterWordFlags(word,0xcu,masks.sparse[word]);
        CHECK(ClusterWords(header,false) == mask);
        CHECK(ClusterWords(header,true) == 0u);
        header |= ClusterWordFlags(word,0xdu,masks.sparse[word]);
        CHECK(ClusterWords(header,true) == mask && ClusterWords(header,false) == mask);
    }
    masks.Build(lights,33,nullptr);
    CHECK(masks.sparse[1] == 1u && !masks.sparse[2] && !masks.dense[0]);
}

TEST(first_lighting_sample_can_seed_the_filter_but_cannot_skip_a_trace)
{
    using namespace DxrReflections;
    CHECK(!HasLightingSample(MissingLightingSample));
    CHECK(!HasLightingSample(std::numeric_limits<float>::quiet_NaN()));
    CHECK(HasLightingSample(InitialLightingSample));
    CHECK(HasLightingSample(0.f));
    CHECK(HasLightingSample(0.01f));
    for (bool adaptive : {false,true})
        for (bool convergedOnly : {false,true})
        {
            CHECK(!StableLightingVariance(InitialLightingSample,1.f,adaptive,convergedOnly));
            CHECK(StableLightingVariance(0.f,1.f,adaptive,convergedOnly));
        }
}

TEST(lighting_reuse_retains_the_noise_limits_of_both_adaptive_phases)
{
    using DxrReflections::StableLightingVariance;
    for (bool adaptive : {false,true})
        for (bool convergedOnly : {false,true})
            for (float peak : {0.f,0.1f,0.25f,1.f})
                for (float variance : {-1.f,0.f,0.00003f,0.00005f,0.00014f,0.0002f,0.00039f,0.0004f})
                {
                    const float noise = 0.006f + 0.04f * peak;
                    bool allowed = variance >= 0.f && variance < 0.0004f;
                    if (adaptive && variance > 4.f*noise*noise) allowed = false;
                    if (adaptive && convergedOnly && variance > noise*noise) allowed = false;
                    CHECK(StableLightingVariance(variance,peak,adaptive,convergedOnly) == allowed);
                }
    CHECK(!StableLightingVariance(std::numeric_limits<float>::quiet_NaN(),0.f,false,false));
}

TEST(scene_fog_slice_count_matches_the_shader_at_budget_transitions)
{
    using DxrReflections::FogSliceCount;
    constexpr unsigned counts[] = {32,32,28,24,24,24,20,16,16};
    for (unsigned i=0; i<9; ++i)
        CHECK(FogSliceCount(float(i)/8.f) == counts[i]);
    for (unsigned i=0; i<4; ++i)
    {
        const float tie = float(2*i+1)/8.f;
        CHECK(FogSliceCount(std::nextafter(tie,0.f)) == 32u-4u*i);
        CHECK(FogSliceCount(std::nextafter(tie,1.f)) == 28u-4u*i);
    }
    CHECK(FogSliceCount(-1.f) == 32u && FogSliceCount(2.f) == 16u);
}

TEST(scene_stable_lighting_extension_respects_both_frames_and_camera_travel)
{
    using DxrReflections::LightingReuseDistance;
    CHECK(LightingReuseDistance(0.f,0.f,0.f) == 50.f);
    CHECK(LightingReuseDistance(1.f,0.f,0.f) == 34.f);
    CHECK(LightingReuseDistance(0.f,1.f,0.f) == 34.f);
    CHECK(LightingReuseDistance(1.f,1.f,9.f) == 31.f);
    CHECK(LightingReuseDistance(0.f,1.f,1600.f) == 0.f);
    CHECK(LightingReuseDistance(0.f,0.5f,9.f) == 46.f);
    CHECK(LightingReuseDistance(0.f,0.f,1024.f) == 32.f);
    for (float current : {0.f,0.5f,1.f})
        for (float prior : {0.f,0.5f,1.f})
            for (float travel : {0.f,0.25f,1.f,5.f,20.f,40.f})
            {
                const float end = LightingReuseDistance(current,prior,travel*travel);
                CHECK(end >= 0.f && end <= 50.f);
                CHECK(end + 1.f <= DxrReflections::LightingFadeStart(current));
                CHECK(!end || end + travel + 1.f <= DxrReflections::LightingFadeStart(prior));
            }
}

TEST(scene_emitter_outliers_need_independent_neighbours_on_thin_receivers)
{
    using DxrReflections::ResolveHasSupport;
    using DxrReflections::ResolveNoiseFloor;
    CHECK(!ResolveHasSupport(0.f, 1.f, false, true));
    CHECK(!ResolveHasSupport(0.05f, 1.f, false, true));
    CHECK(ResolveHasSupport(0.2f, 1.f, false, true));
    CHECK(!ResolveHasSupport(0.2f, 1.5f, true, true));
    CHECK(ResolveHasSupport(0.4f, 1.5f, true, true));
    CHECK(ResolveNoiseFloor(true) > 0.f);
    CHECK(ResolveNoiseFloor(true) < ResolveNoiseFloor(false));

    // The diffuse-only path still needs both minimum weight and a majority.
    CHECK(!ResolveHasSupport(0.5f, 0.1f, false, false));
    CHECK(!ResolveHasSupport(0.8f, 1.f, false, false));
    CHECK(ResolveHasSupport(1.2f, 1.f, false, false));
    CHECK(!ResolveHasSupport(1.f, 0.8f, true, false));
    CHECK(!ResolveHasSupport(1.25f, 1.5f, true, false));
    CHECK(ResolveHasSupport(1.6f, 1.5f, true, false));
}

TEST(scene_resolve_preserves_bilateral_weights_across_the_depth_floor)
{
    using namespace DxrReflections;
    CHECK(ResolveNormalWeight(0.f) == 0.f);
    CHECK(ResolveNormalWeight(1.f) == 1.f);
    for (int i = 0; i <= 4096; ++i)
    {
        const float alignment = i / 4096.f;
        CHECK(std::abs(ResolveNormalWeight(alignment) - std::pow(double(alignment),16)) < 1e-6);
    }
    for (float depth : {0.01f, 9.99f, 10.f, 10.01f, 35.f, 100.f})
        for (float gap : {0.f, 0.01f, 0.2f, 1.f, 50.f})
            for (float d2 : {0.f, 1.f, 2.f, 5.f, 8.f, 13.f, 18.f})
            {
                const double expected = std::exp2(-0.2*d2 - 2.0*gap/(std::max)(0.05,0.005*depth));
                CHECK(std::abs(std::exp2(-0.2f*d2 - gap*ResolvePlaneScale(depth)) - expected) < 1e-6);
            }
}

TEST(scene_resolve_activity_matches_all_owner_footprints_including_halo)
{
    for (unsigned y = 0; y < 6; ++y)
        for (unsigned x = 0; x < 6; ++x)
        {
            unsigned mask = DxrReflections::ResolveOwners(x,y);
            CHECK(mask && mask <= 0xffffu);
            for (unsigned i = 0; i < 16; ++i)
            {
                unsigned u = i % 4, v = i / 4;
                CHECK(DxrReflections::ResolveCentreIndex(u+4u,v+8u) == (v+1u)*6u + u+1u);
                const bool affected = x >= u && x <= u+2 && y >= v && y <= v+2;
                CHECK(bool(mask & (1u << i)) == affected);
                const unsigned expected = affected ? (1u << i) : 0u;
                CHECK(DxrReflections::ResolveOwnerActivity(mask,u,v) == expected);
                CHECK(DxrReflections::ResolveOwnerActivity(mask << 16u,u+4u,v+8u) == (expected << 16u));
                CHECK(DxrReflections::ResolveOwnerActivity(mask | (mask << 16u),u,v) == (expected | (expected << 16u)));
            }
        }
}

TEST(full_size_ssr_guide_covers_every_pixel_the_helper_can_skip)
{
    using DxrReflections::SsrGuideAxis;
    // Match SSRGuide_PS point sample positions against the helper's
    // integer lookup, including a one-pixel image and a 3x3 last cell.
    for (unsigned extent : {1u,2u,3u,4u,5u,7u,8u,9u,533u,853u,1280u,1919u,3840u,8191u})
    {
        const float step = 1.f / extent;
        const unsigned cells = (std::max)(1u, extent / 2);
        unsigned visited = 0;
        for (unsigned cell = 0; cell < cells; ++cell)
        {
            const float uv = (2.f * cell + 0.5f) * step;
            const float third = uv + 2.f * step;
            const bool extra = third < 1.f && third + step > 1.f;
            const unsigned count = extra ? 3u : 2u;
            for (unsigned i = 0; i < count; ++i)
            {
                const auto x = (std::min)(extent - 1, unsigned((uv + i * step) * extent));
                CHECK(SsrGuideAxis(x,extent) == cell);
                if (extent > 1 || !i)
                {
                    CHECK(x == visited);
                    ++visited;
                }
            }
        }
        CHECK(visited == extent);
    }
}

TEST(ssr_shared_halo_matches_the_active_guide_at_odd_edges)
{
    using namespace DxrReflections;
    for (unsigned extent : {1u,2u,3u,7u,8u,9u,11u,13u,15u,17u,533u,853u,1280u,1919u})
    {
        const int size = (std::max)(1,int(extent/2));
        const auto clamp = [size](int x) { return std::clamp(x,0,size-1); };
        for (unsigned x = 0; x < extent; ++x)
        {
            const int start = int(SsrGuideAxis(x & ~7u,extent));
            const int local = int(SsrTileAxis(x,extent));
            const int centre = clamp(int(x/2));
            CHECK(local >= 0 && local < 4);
            for (int step : {-1,0,1})
                CHECK(clamp(start+local+step) == clamp(centre+step));
            // Compare against the actual bilinear footprint at the pixel centre.
            const double projected = (double(x)+0.5)*size/extent - 0.5;
            const int other = clamp(centre + SsrGuideStep(x,extent));
            for (int tap : {clamp(int(std::floor(projected))),clamp(int(std::ceil(projected)))})
                CHECK(tap == centre || tap == other);
        }
    }
}

TEST(half_ssr_resolve_keeps_every_contributing_dxr_texel_across_odd_cell_corners)
{
    using namespace DxrReflections;
    for (unsigned extent : {1u,2u,3u,4u,5u,7u,8u,9u,11u,13u,17u,533u,853u,1280u,1919u,3840u})
    {
        const unsigned cells = (std::max)(1u,extent / 2u);
        std::vector<bool> crosses(extent);
        for (unsigned cell = 0; cell < cells; ++cell)
        {
            // Exact floor and ceil of uv * extent - 0.5. Exclude taps
            // with zero weight when the centre lands on a full texel.
            const unsigned q = (2u * cell + 1u) * extent - cells;
            const unsigned denom = 2u * cells;
            for (unsigned x : {q / denom, (q + denom - 1u) / denom})
            {
                CHECK(x < extent);
                if (x >= extent) continue;
                const unsigned owner = SsrGuideAxis(x,extent);
                CHECK(owner == cell || owner == cell + 1u);
                if (owner != cell) crosses[x] = true;
            }
        }
        for (unsigned x = 0; x < extent; ++x)
            CHECK(SsrPreviousCellTap(x,extent) == crosses[x]);
    }
    // The top-left guide cell (399,249) can need (800,500) even
    // when all five samples around (400,250) are confident SSR hits.
    CHECK(SsrNeedsDiagonal(800,500,853,533));
    CHECK(!SsrNeedsDiagonal(800,500,853,534));
    CHECK(!SsrNeedsDiagonal(800,501,853,533));
    CHECK(!SsrNeedsDiagonal(852,532,853,533));
}

TEST(scene_classification_visits_each_pixel_and_groups_lighting_owners)
{
    for (unsigned phase = 0; phase < 4; ++phase)
    {
        bool seen[64]{};
        for (unsigned lane = 0; lane < 64; ++lane)
        {
            const auto pixel = DxrReflections::ClassifyPixel(lane,phase);
            CHECK(pixel < 64);
            if (pixel >= 64) continue;
            CHECK(!seen[pixel]);
            seen[pixel] = true;
            const unsigned x = pixel % 8, y = pixel / 8;
            CHECK((x % 2 + 2 * (y % 2) == phase) == (lane < 16));
            CHECK((x % 4 == phase % 2 && y % 4 == phase / 2) == DxrReflections::ClassifyAnchor(lane,true));
        }
    }
}

TEST(scene_lighting_classification_preserves_phase_witnesses_and_odd_edges)
{
    using namespace DxrReflections;
    CHECK(SurfaceWords(1920,1080,true) == 2073600u);
    CHECK(SurfaceWords(1920,1080,false) == 518400u);
    for (unsigned phase = 0; phase < 4; ++phase)
    {
        unsigned witnesses[16]{};
        for (unsigned lane = 0; lane < 64; ++lane)
        {
            const unsigned local = ClassifyLightingPixel(lane,phase);
            const unsigned x = local % 16, y = local / 16;
            CHECK(local < 256u);
            CHECK(x % 2 + 2 * (y % 2) == phase);
            const bool anchor = x % 4 == phase % 2 && y % 4 == phase / 2;
            CHECK(anchor == ClassifyAnchor(lane,false));
            const unsigned patch = ClassifyPatch(x,y);
            CHECK(patch == x/4 + 4*(y/4));
            if (anchor && patch < 16) ++witnesses[patch];
        }
        for (unsigned count : witnesses) CHECK(count == 1);

        // Compare with the full grid across single-pixel and partial groups.
        for (unsigned w : {1u,3u,8u,15u,16u,17u,30u,33u})
            for (unsigned h : {1u,2u,13u,16u,17u,31u})
            {
                std::vector<unsigned> samples(SurfaceWords(w,h,false),~0u);
                for (unsigned gy = 0; gy < h; gy += 16)
                    for (unsigned gx = 0; gx < w; gx += 16)
                        for (unsigned lane = 0; lane < 64; ++lane)
                        {
                            const unsigned local = ClassifyLightingPixel(lane,phase);
                            const unsigned u = gx + local % 16, v = gy + local / 16;
                            if ((u & ~1u) >= w || (v & ~1u) >= h) continue;
                            const unsigned x = (std::min)(u,w-1), y = (std::min)(v,h-1);
                            CHECK(ClassifyOwner(lane,false,x,y,w,h));
                            const unsigned index = SurfaceWord(x,y,w,false);
                            CHECK(index < samples.size());
                            if (index >= samples.size()) continue;
                            CHECK(samples[index] == ~0u);
                            samples[index] = SurfaceWord(x,y,w,true);
                        }
                // An inactive 8x8 reflection tile writes only the lighting
                // owners. They must match the compact dispatch even when
                // an odd edge moves the owner outside the first 16 lanes.
                unsigned writes = 0;
                const unsigned columns = (w+7)/8, rows = (h+7)/8;
                for (unsigned group = 0; group < columns*rows; ++group)
                    for (unsigned lane = 0; lane < 64; ++lane)
                    {
                        const unsigned local = ClassifyPixel(lane,phase);
                        const unsigned x = (group % columns)*8 + local % 8;
                        const unsigned y = (group / columns)*8 + local / 8;
                        if (x >= w || y >= h) continue;
                        const bool owner = ClassifyOwner(lane,true,x,y,w,h);
                        CHECK(owner == (x == LightingSampleAxis(x/2,w,phase) &&
                                        y == LightingSampleAxis(y/2,h,phase >> 1u)));
                        if (!owner) continue;
                        const unsigned cell = SurfaceWord(x,y,w,false);
                        CHECK(cell < samples.size() && samples[cell] == SurfaceWord(x,y,w,true));
                        ++writes;
                    }
                CHECK(writes == samples.size());
                unsigned index = 0;
                for (unsigned y = 0; y < h; y += 2)
                    for (unsigned x = 0; x < w; x += 2)
                    {
                        const unsigned px = (std::min)(x + phase % 2,w-1);
                        const unsigned py = (std::min)(y + phase / 2,h-1);
                        CHECK(index < samples.size() && samples[index] == py*w+px);
                        ++index;
                    }
                CHECK(index == samples.size());
            }
    }
}

TEST(scene_vertical_finish_preserves_the_facade_mask_and_existing_materials)
{
    using namespace DxrReflections;
    constexpr auto profile = RayTracingSceneProtocol::WindowFinish;
    constexpr float base = 113.f / 255.f;
    const auto finish = [&](float specular, float gloss, float z, unsigned id)
    {
        const float bound = FinishGlossBound(gloss, specular, profile[0], profile[1], profile[2], profile[3]);
        return VerticalFinishApplies(z, float(id) / 255.f) ? bound : gloss;
    };

    // aprts_03_mh4_lmap shares gloss between stone and two window samples.
    const float pane = finish(100.f / 255.f, base, 0.f, 0);
    const float bright = finish(128.f / 255.f, base, -0.01f, 0);
    CHECK(!MayReflect(100.f / 255.f, 163.f / 255.f, base, 0.5f, 0.f));
    CHECK(MayReflect(100.f / 255.f, 163.f / 255.f, pane, 0.5f, 0.f));
    CHECK(pane > 0.75f && pane < bright && bright <= 0.89f);
    const float motion = RasterHistory::ReflectionMotionConfidence(1.f - pane);
    CHECK(std::abs(RasterHistory::ReflectionMotionGloss(base,motion) - pane) < 1e-6f);
    CHECK(!MayReflect(0.5f, 0.f, bright, 0.5f, 0.f));
    CHECK(!MayReflect(0.5f, 1.f, bright, 0.9f, 0.f));
    CHECK(finish(0.f, base, 0.f, 0) == base);
    CHECK(finish(0.25f, base, 0.f, 0) == base);
    CHECK(finish(0.5f, 0.20f, 0.f, 0) == 0.20f);
    CHECK(finish(0.5f, 0.95f, 0.f, 0) == 0.95f);
    CHECK(finish(0.5f, base, 1.f, 0) == base);
    CHECK(finish(0.5f, base, -1.f, 0) == base);
    CHECK(finish(0.5f, base, 0.f, 2) == base);
    CHECK(finish(0.5f, base, 0.f, 138) == base);
    CHECK(FinishGlossBound(base, 0.5f, 0.f, 0.f, 0.f, 0.f) == base);
    CHECK(MayNeedFacadeRay(base,bright));
    CHECK(NeedsFacadeRay(base,bright,5.f));
    CHECK(NeedsFacadeRay(base,0.79f,11.9f));
    CHECK(!NeedsFacadeRay(base,bright,12.f));
    CHECK(!NeedsFacadeRay(base,0.78f,5.f));
    CHECK(!NeedsFacadeRay(base,finish(0.5f,base,0.f,2),5.f));
    CHECK(!MayNeedFacadeRay(0.95f,0.95f));
}

TEST(scene_rough_facade_attenuates_only_the_sky_fallback)
{
    namespace P = RayTracingSceneProtocol;
    // Mirror the c155/c196 mask in the four deferred lighting variants.
    const auto skyScale = [](float gloss, float z, unsigned id, float fresnel, bool enabled = true)
    {
        const float gap = (std::min)(P::WallGlossEnd - gloss, 0.15f - std::abs(z));
        const float mask = id ? 0.f : std::clamp((std::min)(gap, enabled ? P::WindowFinish[3] : 0.f)
            / P::WallFadeWidth, 0.f, 1.f);
        return 1.f + (fresnel - 1.f) * mask;
    };
    // baywindows_mh8, panel and adjacent pane share the same material ID and normal.
    constexpr float panel = 87.f / 255.f;
    CHECK(skyScale(panel, 0.f, 0, 0.25f) == 0.25f);
    CHECK(skyScale(113.f / 255.f, 0.f, 0, 0.25f) == 1.f);
    CHECK(skyScale(panel, 0.f, 0, 1.f) == 1.f);
    CHECK(skyScale(panel, 0.f, 0, 0.25f, false) == 1.f);
    CHECK(skyScale(panel, 0.f, 130, 0.25f) == 1.f);
    CHECK(skyScale(panel, -0.15f, 0, 0.25f) == 1.f);
    CHECK(std::abs(skyScale(0.39f, 0.f, 0, 0.25f) - 0.625f) < 1.e-5f);
    CHECK(std::abs(skyScale(panel, 0.11f, 0, 0.25f) - 0.625f) < 1.e-5f);
}

TEST(scene_selective_lighting_limits_plane_reuse_and_sampling_weights)
{
    using namespace DxrReflections;
    CHECK(!MayReflect(0.f,1.f,1.f,0.5f,1.f));
    CHECK(!MayReflect(1.f,0.f,1.f,0.5f,1.f));
    CHECK(!MayReflect(1.f,1.f,0.5f,0.5f,0.f));
    CHECK(!MayReflect(1.f,1.f,0.20f,0.5f,1.f));
    CHECK(MayReflect(1.f,1.f,0.21f,0.5f,1.f));
    CHECK(MayReflect(1.f,1.f,0.19f,0.1f,0.f));
    CHECK(MayReflect(1.f/255.f,1.f/255.f,0.51f,0.5f,0.f));
    CHECK(ReceiverRequest(0u,242u) == 0u);
    CHECK(ReceiverRequest(LightSurface,242u) == LightSurface);
    CHECK(ReceiverRequest(ReflectSurface | LightSurface,17u) ==
        (ReflectSurface | LightSurface | (17u << 22u)));
    CHECK(!CanReuseReceiverLighting(HasReceiverMaterials | HasReceiverMotion));
    CHECK(!CanReuseReceiverLighting(HasReceiverMaterials | HasMaterialGuide));
    CHECK(CanReuseReceiverLighting(HasMaterialGuide | HasReceiverMotion));
    CHECK(CanReuseReceiverLighting(HasMaterialGuide | HasReceiverMotion | HasReceiverMaterials));
    CHECK(SameReceiverPlane(1.f,0.01f,0.04f));
    CHECK(!SameReceiverPlane(0.98f,0.f,0.f));
    CHECK(!SameReceiverPlane(1.f,0.02f,0.f));
    CHECK(!SameReceiverPlane(1.f,0.f,0.09f));
    CHECK(SameReceiverPlaneAt(0.95f,0.01f,0.04f,4.f));
    CHECK(!SameReceiverPlaneAt(0.90f,0.f,0.f,4.f));
    CHECK(!SameReceiverPlaneAt(1.f,0.02f,0.f,4.f));
    CHECK(SameReceiverPlaneAt(0.95f,0.03f,0.36f,30.f));
    CHECK(!SameReceiverPlaneAt(0.95f,0.06f,0.36f,30.f));
    CHECK(WaterShoreMaterial(0u));
    CHECK(!WaterShoreMaterial(1u));
    CHECK(!WaterShoreMaterial(2u));
    CHECK(!WaterShoreMaterial(3u));
    CHECK(WaterShoreMaterial(4u));
    CHECK(!WaterShoreMaterial(129u));
    CHECK(GuideSurvival(0.f,0.f) == 1.f);
    CHECK(GuideSurvival(0.1f,1.f) == 1.f);
    CHECK(GuideSurvival(0.f,1.f) == 0.25f);
    CHECK(GuideSurvival(0.02f,0.5f) > GuideSurvival(0.02f,1.f));
    CHECK(GuideMissAge(0u,0u) == 0u);
    CHECK(GuideMissAge(7u,1u) == 8u);
    CHECK(GuideMissAge(8u,1u) == 8u);
    CHECK(GuideMissAge(8u,3u) == 0u);
    CHECK(GuideMissAge(7u,2u) == 0u);
    CHECK(GuideMissAge(5u,0u) == 4u);
}

TEST(world_map_bias_preserves_colour_slots)
{
    using GtaIV::MaterialBias;
    CHECK(MaterialBias(125,-2.f)[0] == 0.f && MaterialBias(125,-2.f)[1] == -2.f);
    CHECK(MaterialBias(413,-2.f)[0] == 0.f && MaterialBias(413,-2.f)[1] == -0.5f);
    CHECK(MaterialBias(588,-0.5f)[0] == -0.25f && MaterialBias(588,-0.5f)[1] == -0.5f);
    for (unsigned id : {0u,601u,~0u})
        CHECK(MaterialBias(id,-2.f)[0] == -2.f && MaterialBias(id,-2.f)[1] == -2.f);
}

TEST(virtual_depth_rejects_misses_and_silhouettes_and_favours_near_hits)
{
    using DxrReflections::VirtualTravelWeight;
    CHECK(VirtualTravelWeight(10.f,5.f,5.f) == 1.f);
    CHECK(VirtualTravelWeight(10.f,5.f,0.f) == 0.f);
    CHECK(VirtualTravelWeight(10.f,-1.f,1.f) == 0.f);
    CHECK(VirtualTravelWeight(10.f,5.f,4.5f) == 0.f);
    CHECK(VirtualTravelWeight(10.f,5.f,6.f) == 0.f);
    const float nearWeight = VirtualTravelWeight(10.f,5.f,4.75f);
    const float farWeight = VirtualTravelWeight(10.f,5.f,5.25f);
    CHECK(nearWeight > farWeight && farWeight > 0.f);
    CHECK(std::abs(nearWeight * 14.75f - farWeight * 15.25f) < 0.00001f);
}

// Model prefix sums and independent atomic reservations in both wave
// arrival orders. The shared range function is used by both HLSL queues.
TEST(material_queue_ranks_cover_partial_tiles_on_wave32_and_wave64)
{
    for (unsigned width : {32u,64u})
    for (unsigned rows = 1; rows <= 8; ++rows)
    for (unsigned cols = 1; cols <= 8; ++cols)
    for (bool reverse : {false,true})
    for (unsigned pattern = 0; pattern < 3; ++pattern)
    {
        unsigned counts = 0, expected = 0;
        unsigned bin[64]{}, prefix[64]{};
        bool live[64]{}, taken[64]{};
        for (unsigned wave = 0; wave < 64/width; ++wave)
        {
            const unsigned start = reverse ? 64-(wave+1)*width : wave*width;
            unsigned votes = 0;
            for (unsigned lane = start; lane < start+width; ++lane)
            {
                live[lane] = lane%8 < cols && lane/8 < rows && (pattern != 2 || lane%3 == 1);
                if (!live[lane]) continue;
                bin[lane] = pattern ? (lane ^ (lane/8)) & 3u : 3u;
                const unsigned shift = bin[lane]*8;
                prefix[lane] = ((counts + votes) >> shift) & 255u;
                votes += 1u << shift;
                ++expected;
            }
            counts += votes;
        }
        for (unsigned i = 0; i < 64; ++i)
        {
            const auto range = DxrReflections::DiffuseOctantRange(counts,0u,bin[i]);
            CHECK(range.count == expected);
            if (!live[i]) continue;
            const unsigned rank = range.offset + prefix[i];
            CHECK(rank < expected);
            if (rank < 64)
            {
                CHECK(!taken[rank]);
                taken[rank] = true;
            }
        }
        for (unsigned i = 0; i < 64; ++i) CHECK(taken[i] == (i < expected));
    }
}
