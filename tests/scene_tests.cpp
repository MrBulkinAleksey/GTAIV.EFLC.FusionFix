#include "check.hpp"
#include "vehicle_plates.hpp"
#include "script_display.hpp"
#include "building_swaps.hpp"
#include "interior_visibility.hpp"
#include "renderer/materials.hpp"
#include "renderer/residency.hpp"
#include "renderer/irradiance_grid.hpp"
#include "helper/effectstudy.hpp"
#include "helper/lightingstudy.hpp"
#include "helper/camera_stability.hpp"
#include "helper/transmissionstudy.hpp"
#include "helper/dxrspritegroups.hpp"
#include "helper/effectorder.hpp"
#include "helper/dxrhybrid.hpp"
#include "helper/dxrbouncesignal.hlsli"
#include "helper/dxrconfidence.hlsli"
#include "helper/dxrmis.hlsli"
#include "helper/dxrsampling.hlsli"
#include "helper/dxrlightbudget.hpp"
#include "helper/dxrlighthistory.hpp"
#include <cmath>
#include <limits>
#include <memory>
#include <string>
#ifdef _WIN32
#include <filesystem>
#include <process.h>
#endif

namespace RS = RenderScene;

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
    uint8_t row[]{0,0,0,0, 12,25,100,127, 42};
    GtaIV::ScriptDisplay::ConvertRow(row,2);
    CHECK(!row[0] && !row[1] && !row[2] && row[3] == 255);
    CHECK(row[4] == 100 && row[5] == 25 && row[6] == 12 && row[7] == 255);
    CHECK(row[8] == 42);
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

TEST(scene_reflector_optics_keep_flat_defaults_and_pack_clearance)
{
    CHECK(RS::PackReflectorOptics(1.f,0.f) == 0xd1000400u);
    CHECK(RS::PackReflectorOptics(1.5f,0.025f) == 0xd1190600u);
    CHECK(!RS::PackReflectorOptics(0.f,0.f));
    CHECK(!RS::PackReflectorOptics(1.f,0.256f));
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
    CHECK(writer.Publish(21,false));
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
        CHECK(RS::IndependentCamera(f.Fx.Debug,packet->RasterDisabled));
        CHECK(packet->RasterDisabled & RS::RasterExperiment::RasterPrimary);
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
                std::memcpy(&mesh,packet->GeometryData+cursor,sizeof(mesh));
                cursor += sizeof(mesh)+RS::GeometryPayload(mesh);
                if (!(mesh.Flags & RS::GeometryFlags::Emissive)) continue;
                ++panels;
                CHECK(mesh.Id == items[4].Id || mesh.Id == items[5].Id);
                CHECK(mesh.Flags & RS::GeometryFlags::HasColors);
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

TEST(scene_irradiance_alternate_slot_and_sparse_age)
{
    using namespace DxrReflections;
    constexpr unsigned mask=(1u<<20u)-1u;
    for (unsigned key : {0u,1u,mask,mask+1u,0xdeadbeefu,0xffffffffu})
    {
        const auto other=AlternateSlot(key,0u,mask);
        CHECK(other<=mask && other!=(key&mask));
    }
    CHECK(AlternateSlot(0u,0u,mask)!=AlternateSlot(mask+1u,0u,mask));
    bool seen[1024]{};
    for (unsigned normal=0;normal<512;++normal)
    {
        const auto address=AlternateSlot(17u,normal,mask);
        CHECK(address!=17u && !seen[address&1023u]);
        CHECK(address==AlternateSlot(17u,normal|0x80000200u,mask));
        seen[address&1023u]=true;
    }
    CHECK(IrradianceAge(1,6)==7 && IrradianceAge(3,4)==7);
    CHECK(IrradianceAge(0,0)==8 && IrradianceAge(0xffffffffu,3)==8);
    CHECK(IrradianceAge(3,5)==8 && IrradianceAge(8,0)==8);
    CHECK(ChooseAlternate(false,1,true,7));
    CHECK(!ChooseAlternate(true,5,false,8));
    CHECK(ChooseAlternate(true,6,true,4));
    CHECK(!ChooseAlternate(true,4,true,4));
    CHECK(ChooseAlternate(false,1,false,8));
    CHECK(!ChooseAlternate(false,8,false,1));
}

TEST(scene_irradiance_parents_require_width_distance_and_agreement)
{
    using namespace DxrReflections;
    CHECK(DistantLevel(3.f,11.99f)==3u && DistantLevel(1.24f,18.f)==3u);
    CHECK(DistantLevel(1.25f,12.f)==4u && DistantLevel(2.5f,13.99f)==4u);
    CHECK(DistantLevel(2.5f,14.f)==5u && DistantLevel(2.49f,17.f)==4u);
    CHECK(!ParentTrusted(3u,7u) && !ParentTrusted(1u,2u));
    CHECK(ParentTrusted(2u,3u));
}

TEST(scene_camera_sobol_stratifies_each_dimension_across_aligned_blocks)
{
    using namespace DxrReflections;
    for (uint32_t base : {0u,256u,0xffffff00u})
    {
        bool seen[CameraPoint{}.size()][256]{};
        for (unsigned f=0;f<256;++f)
        {
            const auto point=CameraSobol(base+f);
            for (unsigned d=0;d<point.size();++d)
            {
                const auto bin=CameraScramble(point[d],d*0x9e3779b9u)>>24u;
                CHECK(!seen[d][bin]);
                seen[d][bin]=true;
            }
        }
    }
    for (unsigned step : {2u,4u,8u})
        for (unsigned phase=0;phase<step;++phase)
        {
            unsigned halves=0;
            for (unsigned i=0;i<16;++i)
                halves |= 1u<<(CameraSobol(phase+i*step)[0]>>31u);
            CHECK(halves==3u);
        }
}

TEST(scene_camera_auxiliary_sobol_pairs_cover_all_four_quadrants)
{
    using namespace DxrReflections;
    for (unsigned pair=4;pair<8;++pair)
        for (unsigned base : {0u,4u,252u,0xfffffffcu})
        {
            unsigned quadrants=0;
            for (unsigned i=0;i<4;++i)
            {
                const auto point=CameraSobol(base+i);
                unsigned x=CameraScramble(point[2*pair],123u)>>31u;
                unsigned y=CameraScramble(point[2*pair+1],0x8192f173u)>>31u;
                quadrants|=1u<<(2*x+y);
            }
            CHECK(quadrants==15u);
        }
}

TEST(scene_camera_area_emitters_have_separate_scrambles_and_temporal_samples)
{
    using namespace DxrReflections;
    unsigned keys[8]{};
    for (unsigned j=0;j<8;++j)
    {
        const unsigned pair=(j&1u) ? 7u : 4u;
        const unsigned key=CameraKey(101,pair,AreaStream(j));
        CHECK(key!=CameraKey(102,pair,AreaStream(j)));
        for (unsigned rank=0;rank<4;++rank)
            CHECK(key!=CameraKey(101,(rank&1u) ? 7u : 4u,rank>>1u));
        for (unsigned prev=0;prev<j;++prev) CHECK(keys[prev]!=key);
        keys[j]=key;
        // The default reference advances both coordinates even without Sobol.
        for (bool y : {false,true})
        {
            const unsigned step=CameraStep(pair,y);
            for (unsigned frame=1;frame<128;++frame)
            {
                const unsigned delta=step*frame;
                CHECK(delta>=512u && (0u-delta)>=512u);
            }
        }
        unsigned quadrants=0;
        for (unsigned frame=0;frame<4;++frame)
        {
            const auto point=CameraSobol(frame);
            const unsigned x=CameraScramble(point[2*pair],key)>>31u;
            const unsigned y=CameraScramble(point[2*pair+1],key^0x2d61abcdu)>>31u;
            quadrants|=1u<<(2*x+y);
        }
        CHECK(quadrants==15u);
    }
}

TEST(scene_camera_blue_noise_slice_and_dimension_addressing)
{
    using namespace DxrReflections;
    CHECK(NoiseFrameOffset(0u)==0u && NoiseFrameOffset(64u)==0u);
    CHECK(NoiseFrameOffset(0xffffffffu)+NoiseSliceBytes==131072u);
    for (unsigned pair=0;pair<16;++pair)
    {
        bool seen[1024]{};
        for (unsigned y=0;y<32;++y)
            for (unsigned x=0;x<32;++x)
            {
                const auto i=BluePairIndex(x,y,pair);
                CHECK(i<1024 && !seen[i]);
                seen[i]=true;
                CHECK(i==BluePairIndex(x+32,y+32,pair));
                CHECK((i>>3u)<128u);
            }
    }
}

TEST(scene_camera_stability_tracks_lags_across_wrap_and_clips_edge_blocks)
{
    RS::CameraStability study;
    for (unsigned frame=0;frame<130;++frame)
    {
        const auto sample=study.Observe(9,7,[&](unsigned x,unsigned y) {
            CHECK(x<9 && y<7);
            return (frame&64u) ? 3.f : 0.f;
        });
        CHECK(sample.samples==6 && sample.mean==((frame&64u) ? 3.0 : 0.0));
        CHECK(sample.rms[0]==((frame && !(frame&63u)) ? 2.0 : 0.0));
        CHECK(sample.rms[3]==(frame>=64 ? 2.0 : 0.0));
    }
    const auto reset=study.Observe(1,1,[](unsigned,unsigned){return 1.f;});
    CHECK(reset.logVariance==0 && !reset.spikes);
    for (unsigned i=1;i<16;++i) study.Observe(1,1,[](unsigned,unsigned){return 1.f;});
    auto bright=study.Observe(1,1,[](unsigned,unsigned){return 15.f;});
    CHECK(bright.spikes==1 && std::abs(bright.logVariance-9.0/17)<1.e-10);
    CHECK(reset.samples==1 && reset.rms[0]==0.0 && reset.rms[3]==0.0);
}

TEST(scene_camera_alternate_checker_keeps_edges_and_temporal_parity)
{
    using namespace DxrReflections;
    CHECK(AllowedDomains==255u && DefaultDomains==7u);
    for (unsigned edge=0;edge<4;++edge)
    {
        unsigned original=0, reversed=0;
        for (unsigned f=0;f<4;++f)
        {
            const unsigned a=CameraPhase(f,edge&1u,edge&2u);
            const unsigned b=CameraPhase(f,edge&1u,edge&2u,true);
            CHECK(edge ? a==b : b==CameraPhase(4u-f,false,false));
            CHECK(((a^(a>>1u))&1u)==((b^(b>>1u))&1u));
            original|=1u<<a;
            reversed|=1u<<b;
        }
        CHECK(original==reversed);
    }
}

TEST(scene_glossy_parent_preserves_camera_cone_and_mirrors)
{
    using DxrReflections::WideGlossyCone;
    for (float pixel : {0.00025f,0.001f,0.02f})
    {
        CHECK(!WideGlossyCone(pixel,pixel));
        CHECK(!WideGlossyCone(pixel+0.014f,pixel));
        CHECK(WideGlossyCone(pixel+0.015f,pixel));
        CHECK(WideGlossyCone(pixel+0.06f,pixel));
    }
}

TEST(scene_irradiance_agreement_keeps_hdr_age_and_tag_bits)
{
    using namespace DxrReflections;
    for (unsigned score=0;score<8;++score)
    {
        const unsigned rg=IrradianceRG(0x7bff0001u,score);
        const unsigned b=IrradianceB(0x3c00u,score) | 0xbada0000u;
        CHECK(IrradianceScore(rg,b)==score);
        CHECK((rg&0x7fff7fffu)==0x7bff0001u);
        CHECK((b&0xffff7fffu)==0xbada3c00u);
        CHECK(IrradianceScore(IrradianceRG(0,score),IrradianceB(0,score))==score);
    }
    CHECK(UpdateAgreement(6,0.9f,1.f)==0);
    CHECK(UpdateAgreement(4,0.24f,1.f)==3);
    CHECK(UpdateAgreement(1,0.f,0.f)==2);
    CHECK(UpdateAgreement(7,0.f,1.f)==7);
    CHECK(RefreshInterval(0,7)==1 && RefreshInterval(1,4)==2);
    CHECK(RefreshInterval(2,4)==4 && RefreshInterval(4,4)==5 && RefreshInterval(7,7)==7);
}

TEST(scene_shadow_census_groups_current_sources_and_missing_timestamps)
{
    namespace F=RS::LightFlags;
    DxrReflections::ShadowWork work{};
    const uint32_t row[]={1,2,3,4,0xffffffffu,6,7,8};
    work.Add(F::Lamp,row,true,0.125);
    work.Add(F::Lamp,row,false,0.0);
    work.Add(F::MovingSource|F::Lamp,row,true,0.0);
    work.Add(F::Window|F::Fill,row,false,0.0);
    work.Add(F::Fill,row,true,0.25);
    CHECK(work.values[0][0]==2ull*0xffffffffu && work.values[0][1]==12u);
    CHECK(work.values[0][4]==1 && work.values[0][5]==1 && work.values[0][6]==125000u);
    CHECK(work.values[1][4]==1 && work.values[1][5]==0);
    CHECK(work.values[2][2]==7 && work.values[2][3]==8);
    CHECK(work.values[3][6]==250000u);
}

TEST(scene_variable_gi_update_period_bounds_rotating_deferrals)
{
    using namespace DxrReflections;
    unsigned history=GiVariation(0,20);
    CHECK(GiUpdatePeriod(history,8,true)==4u);
    CHECK(GiUpdatePeriod(GiVariation(history,23),8,true)==2u);
    history=GiVariation(history,20);
    CHECK(GiUpdatePeriod(history,8,true)==4u);
    CHECK(GiUpdatePeriod(GiVariation(history,20),8,true)==4u);
    history=GiVariation(GiVariation(history,20),20);
    CHECK(GiUpdatePeriod(history,5,true)==4u);
    CHECK(GiUpdatePeriod(history,8,false)==4u);
    CHECK(GiUpdatePeriod(history,6,true)==8u);
    CHECK(GiUpdatePeriod(GiVariation(history,25),8,true)==1u);
    CHECK(GiUpdatePeriod(2048,8,true)==1u);
    // Every rolling eight-frame window visits all available corners
    // even on the last row or column of an odd-sized image.
    for (unsigned edge=0;edge<4;++edge)
        for (unsigned first=0;first<8;++first)
            for (unsigned salt=0;salt<2;++salt)
            {
                unsigned due=0, available=0;
                for (unsigned f=first;f<first+8;++f)
                {
                    const unsigned bit=1u<<CameraPhase(f,(edge&1u)!=0,(edge&2u)!=0);
                    available |= bit;
                    if (!DeferGiOwner(f,salt)) due |= bit;
                }
                CHECK(due==available);
            }
}

TEST(scene_variable_gi_separates_first_measurements_from_brightness_jumps)
{
    using namespace DxrReflections;
    for (unsigned bin=0;bin<64;++bin)
    {
        const unsigned fresh=GiVariation(0,bin);
        const unsigned jump=GiVariation(GiVariation(0,bin^32u),bin);
        CHECK(fresh<=64u && jump>64u && jump<=512u);
        CHECK(GiUpdatePeriod(fresh,8,true)==(bin==63u ? 1u : 4u));
        CHECK(GiUpdatePeriod(jump,8,true)==1u);
        CHECK(GiSearchCount(jump,8,1)==4u);
        // The jump marker lasts for one scheduling decision. Start
        // accumulating variance again from the new luminance.
        for (unsigned next=0;next<64;++next)
            CHECK(GiVariation(jump,next)==GiVariation(fresh,next));
    }
}

TEST(scene_direct_reservoir_confidence_needs_matching_power_and_live_history)
{
    using namespace DxrReflections;
    CHECK(!DiAgreement(0u,1.f,1.f));
    CHECK(!DiAgreement(LampHintWord(13u,42u,3u),1.f,1.f));
    unsigned word=0x3c000dffu; // M=13, lamp 255, normalization 1
    CHECK(!DiAgreement(word|0x3000u,1.f,1.f));
    for (unsigned i=1;i<=3;++i)
    {
        const unsigned score=DiAgreement(word,0.98f,1.f);
        CHECK(score==i && DiSearchCount(score,1u)==(i==3 ? 1u : 4u));
        word=(word & ~0xc000u) | (score<<14u);
        CHECK(!LampHintLife(word) && (word&0xffff3fffu)==0x3c000dffu);
    }
    CHECK(DiAgreement(word,1.f,1.f)==3u && DiSearchCount(3u,4u)==4u);
    CHECK(!DiAgreement(word,1.2f,1.f) && !DiAgreement(word,0.8f,1.f));
}

TEST(scene_guided_lamp_pair_retains_uniform_energy_with_stale_visibility)
{
    using namespace DxrReflections;
    // Include a previously blocked lamp becoming the only bright source.
    for (bool firstBlocked : {false,true})
        for (float a : {0.f,1.f,64.f})
            for (float b : {0.f,1.f,64.f})
            {
                const float p=LampPairProbability(firstBlocked);
                CHECK(p>=0.25f && p+LampPairProbability(!firstBlocked)==1.f);
                const float mean=p*a*LampPairCorrection(firstBlocked)+
                    (1.f-p)*b*LampPairCorrection(!firstBlocked);
                CHECK(std::abs(mean-0.5f*(a+b))<0.00001f);
            }
}

TEST(scene_sampled_lamp_hint_excludes_reservoirs_and_motion)
{
    using namespace DxrReflections;
    CHECK(!LampHintLife(0u));
    CHECK(!LampHintWord(256u,42u,3u));
    CHECK(!LampHintWord(42u,42u,4u));
    for (unsigned id=0;id<256;++id)
    {
        unsigned word=LampHintWord(id,0xffffu,3u);
        for (unsigned life=3;life;--life)
        {
            CHECK(LampHintLife(word)==life && (word&255u)==id);
            CHECK((word>>16u)==0xffffu && (word&0x3f00u)==0u);
            CHECK(!LampHintLife(word|0x100u) && !LampHintLife(word|0x1000u));
            word=LampHintWord(id,word>>16u,LampHintLife(word)-1u);
        }
        CHECK(word==0u);
    }
}

TEST(scene_path_roughness_protects_primary_and_glossy_chains)
{
    using DxrReflections::PathRoughness;
    CHECK(PathRoughness(0.1f,0,false)==0.1f);
    CHECK(PathRoughness(0.065f,1,false)==0.065f);
    CHECK(PathRoughness(0.1f,1,true)==0.1f);
    CHECK(PathRoughness(0.1f,2,true)==0.1f);
    CHECK(PathRoughness(0.1f,1,false)==0.18f);
    CHECK(PathRoughness(0.2f,2,false)==0.28f);
    CHECK(PathRoughness(0.5f,2,false)==0.5f);
}

TEST(scene_gi_variation_requires_history_and_periodic_full_search)
{
    using namespace DxrReflections;
    unsigned history=0;
    for (unsigned i=0;i<3;++i)
    {
        history=GiVariation(history,24);
        CHECK(GiSearchCount(history,8,1)==4u);
    }
    history=GiVariation(history,24);
    CHECK(GiSearchCount(history,8,1)==1u && GiSearchCount(history,0,1)==2u);
    CHECK(GiSearchCount(history,8,4)==4u);
    CHECK(GiSearchCount(GiVariation(history,29),8,1)==4u);
    CHECK(GiSearchCount(GiVariation(history,30),8,1)==4u);
    CHECK(GiUpdatePeriod(GiVariation(history,30),8,true)==1u);
    CHECK(GiSearchCount(0,8,1)==4u && GiSearchCount(2048,8,1)==4u);
    for (unsigned old=0;old<=2048;++old)
        for (unsigned bin=0;bin<64;++bin)
        {
            const unsigned next=GiVariation(old,bin);
            CHECK(next>=1 && next<=2048 && ((next-1)&63u)==bin);
        }
}

TEST(scene_camera_budget_limits_spikes_and_recovers_slowly)
{
    DxrReflections::CameraBudget budget{};
    auto feed=[&](unsigned n, double ratio) {
        for (unsigned i=0;i<n;++i) budget.Observe(ratio);
    };
    feed(5,3.0);
    feed(1,1.0);
    feed(11,1.15);
    CHECK(!budget.level);
    feed(1,1.15);
    CHECK(budget.level==1);
    feed(6,2.0);
    CHECK(budget.level==2);
    feed(90,2.0);
    CHECK(budget.level==8 && budget.Pressure()==1.f);
    feed(23,0.5);
    feed(2,0.95);
    CHECK(budget.level==8);
    feed(24,0.8);
    CHECK(budget.level==7);
    feed(240,0.5);
    CHECK(!budget.level);
}

TEST(scene_lamp_feedback_survives_reordering_only_within_the_epoch)
{
    DxrReflections::LightDemand feedback{};
    RS::Light lights[3]{};
    for (unsigned i=0;i<3;++i)
    {
        lights[i].Position[0]=float(i);
        lights[i].Flags=RS::LightFlags::Lamp;
        lights[i].InverseRadius=0.1f;
        lights[i].Color[0]=1.f;
    }
    feedback.previous.push_back({lights[2],feedback.Score(0,200000,false)});
    std::swap(lights[2],lights[1]);
    CHECK(feedback.Weight(lights[1],60,0)>1.f);
    CHECK(feedback.Weight(lights[1],60,0,8)==0.f);
    feedback.previous.front().tests=2048u;
    CHECK(feedback.Weight(lights[1],60,0,8)>1.f);
    CHECK(feedback.Weight(lights[2],60,0)==1.f && feedback.Weight(lights[1],60,1)==1.f);
    CHECK(feedback.Weight(lights[1],121,0)==1.f);
    CHECK(feedback.Score(100000,0,true)<feedback.Score(100000,0,false));
    DxrReflections::LampShadowCache cache{};
    DxrReflections::HybridInfo info{};
    float eye[3]{},origin[2]{-192,-192},weights[3]{0.f,feedback.Weight(lights[1],60,0),1.f};
    uint32_t geometry[256]{},moving[256]{};
    cache.Prepare(info,lights,eye,origin,geometry,moving,60,0,{},weights);
    CHECK(info.lights[0]==2u && info.lights[1]==2u);
    cache.Complete(0);
    cache.Complete(1);
    cache.Prepare(info,lights,eye,origin,geometry,moving,61,0,{},weights);
    CHECK(!cache.bindings[0] && cache.bindings[1] && cache.bindings[2]);
    CHECK(info.lights[0]==3u);
}

TEST(scene_sun_cache_scrolls_only_exposed_strips)
{
    using Cache=DxrReflections::SunCache;
    Cache cache{};
    float eye[3]{},sun[3]{0,0,1};
    uint32_t keys[Cache::Count]{};
    cache.Prepare(eye,sun,1,0,keys,false);
    CHECK(cache.mask==1023u);
    for (unsigned i=0;i<10;++i)
        CHECK(cache.updates[i].pixels==Cache::Address(i).size*Cache::Address(i).size);
    cache.Prepare(eye,sun,1,1,keys,false);
    CHECK(cache.mask==((1u<<5)|(1u<<6)|(1u<<8)));
    const float step=Cache::Extent(0)*2.f/2048.f;
    eye[0]=64*step;
    eye[1]=-32*step;
    cache.Prepare(eye,sun,1,2,keys,false);
    CHECK(cache.projection[0].wrap[0]==64 && cache.projection[0].wrap[1]==32);
    CHECK(cache.updates[0].pixels==64*2048+32*(2048-64));
    CHECK(cache.mask&(1u<<7));
    eye[0]=eye[1]=0;
    cache.Prepare(eye,sun,1,3,keys,false);
    CHECK(!cache.projection[0].wrap[0] && !cache.projection[0].wrap[1]);
    CHECK(cache.updates[0].pixels==64*2048+32*(2048-64));
    CHECK(cache.mask&(1u<<9));
    ++keys[3];
    cache.Prepare(eye,sun,1,4,keys,false);
    CHECK((cache.mask&31u)==8u);
    CHECK(cache.updates[3].pixels==1024*1024);
    sun[0]=0.6f;
    sun[2]=0.8f;
    cache.Prepare(eye,sun,1,5,keys,false);
    CHECK(cache.mask==1023u);
    cache.Prepare(eye,sun,2,6,keys,false);
    CHECK(cache.mask==1023u);
    cache.Prepare(eye,sun,2,7,keys,true);
    CHECK(cache.mask==1023u);
}

TEST(scene_sun_cache_refreshes_moving_layers_after_one_missed_frame)
{
    using Cache=DxrReflections::SunCache;
    Cache cache{};
    float eye[3]{},sun[3]{0,0,1};
    uint32_t keys[Cache::Count]{};
    cache.Prepare(eye,sun,1,1,keys,false);
    cache.Prepare(eye,sun,1,3,keys,false);
    CHECK((cache.late&3u)==3u && !cache.rotated);
    CHECK(!(cache.mask&3u) && (cache.mask&96u)==96u);
    CHECK(!cache.updates[0].pixels && !cache.updates[1].pixels);
    ++keys[0];
    cache.Prepare(eye,sun,1,5,keys,false);
    CHECK((cache.rebuilt&3u)==1u && cache.changedKeys==1u);
    cache.Prepare(eye,sun,1,8,keys,false);
    CHECK((cache.rebuilt&3u)==3u);
    sun[0]=0.6f;
    sun[2]=0.8f;
    cache.Prepare(eye,sun,1,10,keys,false);
    CHECK((cache.rotated&cache.rebuilt&3u)==3u);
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
}

TEST(scene_camera_comparison_switches_preserve_interactive_and_reference_masks)
{
    namespace S = RS::CameraSampling;
    CHECK(S::Interactive==95u);
    CHECK((S::Allowed & S::Reference)==0u);
    CHECK((S::Allowed & ~(S::Diagnostics|S::Experiments|S::InlineSecond|S::InlineFilm|S::InlineSun|S::AllCascades|
        S::LegacySunKeys|S::NoFilmLighting|S::InlineFirst|S::SmallFilmHistory))==S::Interactive);
    CHECK((S::Allowed & ~(S::Diagnostics|S::Experiments))==32735u);
}

TEST(scene_replay_masks_use_bit_domains_independent_of_archive_frame_limit)
{
    uint32_t parsed = 0;
    for (uint32_t mask : {0u,31u,95u,223u,351u,607u,1119u,2143u,4191u,8287u,9183u,16479u,32735u,
                          RS::CameraSampling::Allowed})
    {
        CHECK(RS::Archive::ParseMask(std::to_wstring(mask).c_str(),RS::CameraSampling::Allowed,parsed));
        CHECK(parsed == mask);
    }
    for (auto invalid : {L"",L"32",L"2147483680",L"-1",L"+1",L" 1",L"95x",L"4294967296",L"4294967391"})
        CHECK(!RS::Archive::ParseMask(invalid,RS::CameraSampling::Allowed,parsed));
    CHECK(RS::Archive::ParseMask(L"2147483743",RS::CameraSampling::Allowed,parsed));
    CHECK(parsed==(RS::CameraSampling::Interactive|RS::CameraSampling::RoughParent));
    CHECK(RS::Archive::ParseMask(L"1073741824",RS::RasterDisable::UserMask,parsed));
    CHECK(parsed == RS::RasterDisable::FilmRate);
    CHECK(!RS::Archive::ParseMask(L"128",RS::RasterDisable::UserMask,parsed));
}

TEST(scene_sampling_domains_preserve_plain_masks_and_reject_partial_overrides)
{
    using namespace DxrReflections;
    RS::CameraPathPolicy policy{};
    uint32_t mask=0, domains=DefaultDomains;
    CHECK(RS::Archive::ParseSampling(L"95",AllowedDomains,mask,domains,policy));
    CHECK(mask==95 && domains==7);
    CHECK(RS::Archive::ParseSampling(L"2147483743:1",AllowedDomains,mask,domains,policy));
    CHECK(mask==2147483743u && domains==DomainDiffuse);
    CHECK(RS::Archive::ParseSampling(L"2147483743:1+7",AllowedDomains,mask,domains,policy));
    CHECK(policy.study==7 && policy.Domains(domains)==1793 && !policy.Pack());
    for (auto bad : {L"95+16",L"95+",L"95++1",L"1+2",L"0+4",L"95+4294967296",L"95:",L":1",L"1:2:4",L"32:1",L"95:256",L"95:-1",L"95:4294967296"})
    {
        CHECK(!RS::Archive::ParseSampling(bad,AllowedDomains,mask,domains,policy));
        CHECK(mask==2147483743u && domains==DomainDiffuse);
    }
}

TEST(scene_network_isolates_banks_and_requires_fresh_observations)
{
    using namespace DxrReflections;
    static_assert(StudyNeural==RS::CameraStudy::Neural && StudyTrainOnly==RS::CameraStudy::TrainOnly);
    static_assert(WorldSlots%8==0 && (WorldSlots&(WorldSlots-1u))==0);
    RS::CameraPathPolicy p{};
    p.study=StudyTrainOnly;
    CHECK(!p.Valid(1048671));
    p.study|=StudyNeural;
    CHECK(p.Valid(1048671) && !p.Valid(1048671|RS::CameraSampling::NoWorldDiffuse));
    unsigned updates=0;
    for (unsigned i=0;i<8;++i)
    {
        CHECK(NetworkDue(3u,1u,i));
        updates+=NetworkDue(4u,1u,i);
    }
    CHECK(updates==2u);
}

TEST(scene_replay_vertical_fov_ignores_lens_shift_and_scale)
{
    float clip[4][4]{};
    CHECK(RS::Archive::VerticalFov(clip)==0.785398f);
    clip[1][0]=2.f;
    clip[1][1]=0.1f;
    clip[3][1]=-2.f;
    CHECK(std::abs(RS::Archive::VerticalFov(clip)-1.57079633f)<1e-5f);
}

TEST(scene_tail_reservoir_rejects_mismatched_paths_and_bounds_jacobians)
{
    using namespace DxrReflections;
    CHECK(StudyDiffuseTail==RS::CameraStudy::DiffuseTail);
    RS::CameraPathPolicy p{};
    p.study=StudyDiffuseTail;
    CHECK(!p.Valid(1048671));
    p.depth=2;
    CHECK(!p.Valid(95) && p.Valid(1048671));
    p.study=StudyGlossyPrefix;
    CHECK(!p.Valid(1048671));
    p.study|=StudyDiffuseTail;
    CHECK(p.Valid(1048671));
    p.study|=StudyPathGuide;
    CHECK(!p.Valid(1048671));
    CHECK(TailMinimumRoughness(RS::InstanceFlags::Masonry)==0.67f);
    CHECK(TailMinimumRoughness(RS::InstanceFlags::Pavement)==0.72f);
    CHECK(TailMinimumRoughness(0)==0.72f);
    CHECK(TailJacobian(0,0)==0 && TailJacobian(1,0.49f)==0 && TailJacobian(1,2.01f)==0);
    CHECK(TailJacobian(1,0.5f)==0.5f && TailJacobian(1,2)==2);
    for (float j : {0.5f,1.f,2.f})
    {
        float a=3.f,b=7.f,total=a+b*j;
        float expected=(a/total)*(total/(2*a))+(b*j/total)*(total/(2*b));
        CHECK(std::abs(expected-0.5f*(1.f+j))<1.e-6f);
    }
}

TEST(scene_guiding_keeps_every_sector_reachable_and_normalizes_the_mixture)
{
    using namespace DxrReflections;
    CHECK(StudyPathGuide==RS::CameraStudy::PathGuide && StudyStorage==RS::CameraStudy::Storage);
    CHECK(StudyBytes==4u*1024u*1024u && (StudySlots&(StudySlots-1))==0);
    CHECK(SectorRatio(0,0)==1.f && SectorRatio(0,1)==0.5f);
    float sum=0.f;
    for (unsigned i=0;i<8;++i) sum+=SectorRatio(float(i),28.f);
    CHECK(std::abs(sum-8.f)<1e-5f);
}

TEST(scene_ggx_visible_normals_match_uncapped_direct_transport)
{
    using namespace DxrReflections;
    CHECK(GgxAlpha(0.f)==GgxAlpha(0.05f) && GgxAlpha(0.5f)==0.25f);
    for (float roughness : {0.f,0.1f,0.5f,1.f})
    {
        const float a=GgxAlpha(roughness), a2=a*a;
        CHECK(std::abs(GgxDistribution(a2,1.f)*3.14159265f*a2-1.f)<1e-5f);
        for (float nv : {1e-8f,0.001f,0.3f,1.f})
            for (float nl : {1e-8f,0.005f,0.7f,1.f})
            {
                const float v=GgxSmithRoot(a2,nv), l=GgxSmithRoot(a2,nl);
                const float weight=GgxVisibleWeight(nv,nl,v,l);
                CHECK(weight>0.f && weight<=1.000001f);
                for (float nh : {0.01f,0.99f,1.f})
                {
                    const float d=GgxDistribution(a2,nh);
                    const float pdf=GgxVisibleDensity(d,nv,v);
                    const double direct=0.5*nl*d/(double(nl)*v+double(nv)*l);
                    CHECK(std::isfinite(pdf) && pdf>0.f);
                    CHECK(std::abs(pdf*weight-direct)<1e-5*direct);
                }
            }
    }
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
    CHECK(MeshDensity(1,true,2,4)==1.f);
    CHECK(MeshDensity(0.5f,false,2,4)==1.f);
    CHECK(SignDensity(1,1)==1.f && SignDensity(1,0.5f)==8.f);
    CHECK(CosineDensity(-1)==0.f && std::abs(CosineDensity(1)*3.14159265f-1)<1e-6f);
    CHECK(EmitterBalance(1e-10f,0)==1.f && GuideFactor(0.1f,0,true)==0.f);
    CHECK(GuideFactor(0.2f,0.1f,false)==1.f && GuideFactor(0.1f,0.2f,false)==0.5f);
    const float overlap=MeshDensity(0.75f,true,2,4)+MeshDensity(0.25f,false,1,2);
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

TEST(scene_guided_emitter_diagnostics_preserve_directional_energy)
{
    using namespace DxrReflections;
    // The independent mesh proposal has density q. Only the BSDF sample
    // changes density when the sector distribution is nonuniform.
    for (float mass : {0.f,0.125f,1.f})
        for (float q : {0.f,0.01f,0.3f,100.f})
            for (bool power : {false,true})
            {
                const float p=CosineDensity(0.7f);
                const float ratio=SectorRatio(mass,1.f);
                const float sampled=p*ratio;
                const float control=sampled/ratio;
                const float mis=sampled*EmitterBalance(p,q,power)/ratio+q*GuideFactor(p,q,true,power);
                CHECK(std::abs(control-p)<1e-6f*p);
                CHECK(std::abs(mis-p)<1e-6f*p);
            }
}

TEST(scene_pt_depth_and_roulette_are_atomic_and_compensated)
{
    using namespace DxrReflections;
    uint32_t mask=0, domains=DefaultDomains;
    RS::CameraPathPolicy policy{};
    auto parse = [&](const wchar_t* text) {
        return RS::Archive::ParseSampling(text,AllowedDomains,mask,domains,policy);
    };
    CHECK(parse(L"95:7:1") && policy.Pack()==1u);
    CHECK(parse(L"95:7:2:100:0") && SecondSurvival(0.01f,policy.Pack())==1.f);
    CHECK(parse(L"95:64:3:25:100"));
    CHECK(SecondSurvival(0.01f,policy.Pack())==0.25f && ThirdSurvival(0.01f,policy.Pack())==1.f);
    for (auto bad : {L"95:7:3:75",L"95:7:3:25:91",L"95:7:3:24:0",L"95:7:0:101:0",L"95:7:3:0:9",
                     L"31:7:3:50:12",L"95:7:1:50:0",L"95:7:2:0:90",L"95:7:3:0:0:",L"95:7::0:0"})
    {
        CHECK(!parse(bad));
        CHECK(mask==95 && domains==64 && policy.Pack()==(3u | (25u<<8u) | (100u<<16u)));
    }
    CHECK(parse(L"95:7") && !policy.Pack());
    CHECK(SecondSurvival(0.1f,0)==0.5f && SecondSurvival(0.2f,0)==0.8f);
    CHECK(ThirdSurvival(0.01f,0)==0.12f && ThirdSurvival(1.f,0)==0.90f);
    CHECK(parse(L"95:7:0:75:25"));
    for (float probability : {SecondSurvival(0.1f,policy.Pack()),ThirdSurvival(0.01f,policy.Pack())})
    {
        double sum=0;
        for (unsigned i=0;i<100;++i)
            if ((i+0.5)/100 < probability) sum+=1.0/probability;
        CHECK(std::abs(sum-100.0)<1e-8);
    }
}

TEST(scene_bounce_distance_preserves_black_samples_and_reprojected_zero)
{
    using namespace DxrReflections;
    CHECK(!HasBounce(0.f));
    CHECK(!HasBounce(-0.f));
    CHECK(!HasBounce(std::numeric_limits<float>::quiet_NaN()));
    for (float distance : {0.f, 1.f, 23.5f, 65472.f})
    {
        float encoded = EncodeBounce(distance);
        CHECK(HasBounce(encoded) && HasBounce(-encoded));
        CHECK(BounceDistance(encoded) == distance);
        CHECK(BounceDistance(-encoded) == distance);
        CHECK(EncodeBounce(BounceDistance(-encoded)) == encoded);
    }
    CHECK(EncodeBounce(65504.f) != EncodeBounce(0.f));
}

TEST(scene_hit_batches_cover_partial_rows_and_stay_under_the_scratch_budget)
{
    using Q = DxrReflections::HitQueueLayout;
    CHECK(Q::BatchSize(0,0) == 0);
    CHECK(Q::BatchSize(2048,2048) == Q::Limit);
    CHECK(Q::BatchSize(1919,1079) == 1919u*1079);
    CHECK(Q::BatchSize(16384,16384) == 0);
    for (unsigned w : {2049u,3440u,3840u,4095u,7680u})
    {
        constexpr unsigned h = 2161;
        const unsigned n = Q::BatchSize(w,h);
        CHECK(n && n <= Q::Limit && n % (8u*w) == 0u);
        CHECK((w*h+n-1)/n <= DxrReflections::MaxHitBatches);
        CHECK(n*DxrReflections::HitPacketBytes <= (192u<<20));
    }
}

TEST(scene_camera_phase_tracks_checkerboard_and_partial_cells)
{
    using DxrReflections::CameraPhase;
    unsigned seen = 0;
    for (unsigned f = 0; f < 4; ++f)
    {
        const unsigned p = CameraPhase(f,false,false);
        CHECK(p < 4);
        CHECK(((p ^ (p >> 1)) & 1) == (f & 1));
        CHECK(CameraPhase(f,true,false) == 2*(f & 1));
        CHECK(CameraPhase(f,false,true) == (f & 1));
        CHECK(CameraPhase(f,true,true) == 0);
        seen |= 1u << p;
    }
    CHECK(seen == 15u);
}

TEST(scene_clearcoat_history_is_bounded_and_disjoint_from_mirrors)
{
    using Layout=DxrReflections::LayerHistoryLayout;
    CHECK(Layout::Film(800,600)==65536u);
    CHECK(Layout::Film(1280,800)==131072u);
    CHECK(Layout::Film(1920,1080)==262144u);
    CHECK(Layout::Film(3840,2160)==262144u);
    CHECK(Layout::Bytes(Layout::Small)==15u*1024u*1024u);
    CHECK(Layout::Bytes(Layout::Film(3840,2160))==24u*1024u*1024u);
}

TEST(scene_sun_keys_track_only_depth_casters_in_light_space)
{
    using Cache=DxrReflections::SunCache;
    float eye[3]{},sun[3]{0,0,1},low[3]{-1,-1,-1},high[3]{1,1,1};
    float m[3][4]={{1,0,0,0},{0,1,0,0},{0,0,1,200}};
    auto keys=[&](uint64_t id,bool cutout) {
        Cache::Caster caster(id,36,cutout,m,low,high);
        std::array<uint32_t,Cache::Count> k{};
        caster.Accumulate(eye,sun,k.data());
        return k;
    };
    const auto base=keys(1,false);
    CHECK(base[0] && base[4]);
    CHECK(base!=keys(1,true) && base!=keys(2,false));
    m[2][3]+=1;
    CHECK(base!=keys(1,false));
    m[0][3]=150;
    const auto offset=keys(1,false);
    CHECK(!offset[0] && !offset[1] && offset[2]);
    m[0][3]=0;
    m[0][0]=m[1][1]=m[2][2]=0.001f;
    const auto tiny=keys(1,false);
    CHECK(tiny[0] && tiny[1] && !tiny[2] && !tiny[3] && !tiny[4]);
}

TEST(scene_sun_budget_unbinds_disabled_cascades_and_rebuilds_on_return)
{
    DxrReflections::SunCache cache{};
    float eye[3]{},sun[3]{0,0,1};
    uint32_t keys[5]{};
    cache.Prepare(eye,sun,1,1,keys,false,21,true);
    cache.Prepare(eye,sun,1,2,keys,false,21,true,2);
    CHECK(!(cache.mask & (28u | (28u<<5))));
    CHECK(!cache.projection[2].axis[2] && !cache.state[4].valid);
    cache.Prepare(eye,sun,1,3,keys,false,21,true,3);
    CHECK(cache.state[2].valid && (cache.rebuilt&4u));
}

TEST(scene_sun_feedback_sleeps_and_rebuilds_without_stale_depth)
{
    using Cache=DxrReflections::SunCache;
    Cache cache{};
    float eye[3]{},sun[3]{0,0,1};
    uint32_t keys[Cache::Count]{},hits[Cache::Count]{0,0,500,500,1};
    cache.Prepare(eye,sun,1,1,keys,false,22,true);
    cache.Observe(hits,2,22);
    cache.Observe(hits,1,21);
    cache.Observe(hits,1,22);
    CHECK(!cache.dormant);
    cache.Observe(hits,1,22);
    cache.Prepare(eye,sun,1,2,keys,false,22,true);
    CHECK(cache.dormant==16u && !cache.state[4].valid);
    CHECK(!cache.projection[4].axis[2] && !(cache.mask&528u));
    hits[4]=2000;
    cache.Observe(hits,1,22);
    CHECK(cache.dormant==16u);
    hits[4]=4096;
    cache.Observe(hits,1,22);
    cache.Prepare(eye,sun,1,3,keys,false,22,true);
    CHECK(!cache.dormant && (cache.mask&528u)==528u);
    CHECK(cache.updates[4].pixels==512*512);
    ++keys[2]; ++keys[3]; ++keys[4];
    for (unsigned frame=4;frame<=6;++frame)
    {
        cache.Prepare(eye,sun,1,frame,keys,false,22,true);
        const auto refreshed=cache.mask&28u;
        CHECK(refreshed && !(refreshed&(refreshed-1)));
        CHECK(cache.rebuilt==refreshed && !(cache.deferred & refreshed));
        if (frame==4) CHECK(cache.changedKeys==28u && (cache.deferred|refreshed)==28u);
        for (unsigned i=2;i<5;++i)
            CHECK(cache.state[i].valid==(cache.projection[i].axis[2]!=0.f));
    }
    for (unsigned i=2;i<5;++i) CHECK(cache.state[i].valid && cache.state[i].key==keys[i]);
    cache.Prepare(eye,sun,1,7,keys,true,22,true);
    CHECK(cache.mask==1023u);
}

TEST(scene_lamp_tiers_are_disjoint_and_hysteretic)
{
    using Cache=DxrReflections::LampShadowCache;
    using Sun=DxrReflections::SunCache;
    bool used[Sun::Height/64][Sun::Width/64]{};
    for (unsigned i=0;i<2*Sun::Count;++i)
    {
        const auto a=Sun::Address(i);
        CHECK(a.x+a.size<=Sun::Width && a.y+a.size<=Sun::Height);
        if (a.x+a.size>Sun::Width || a.y+a.size>Sun::Height) continue;
        for (unsigned y=a.y/64;y<(a.y+a.size)/64;++y)
            for (unsigned x=a.x/64;x<(a.x+a.size)/64;++x)
            {
                CHECK(!used[y][x]);
                used[y][x]=true;
            }
    }
    for (unsigned slot=0;slot<Cache::Static+Cache::Dynamic;++slot)
        for (unsigned face=0;face<6;++face)
        {
            auto a=Cache::Address(slot,face);
            CHECK(a.size==(slot<8 || slot>=64 ? 256u : slot<32 ? 128u : 64u));
            CHECK(a.y>=4096 && a.x+a.size<=Cache::Width && a.y+a.size<=Cache::Height);
            if (a.x+a.size>Cache::Width || a.y+a.size>Cache::Height) continue;
            for (unsigned y=a.y/64;y<(a.y+a.size)/64;++y)
                for (unsigned x=a.x/64;x<(a.x+a.size)/64;++x)
                {
                    CHECK(!used[y][x]);
                    used[y][x]=true;
                }
        }
    CHECK(Cache::Tier(25.f,0)==0 && Cache::Tier(25.f,1)==1);
    CHECK(Cache::Tier(27.f,0)==1 && Cache::Tier(23.f,1)==0);
    CHECK(Cache::Tier(60.f,1)==1 && Cache::Tier(60.f,2)==2);
    CHECK(Cache::Tier(62.f,1)==2 && Cache::Tier(55.f,2)==1);
}

TEST(scene_lamp_cache_warms_one_static_cube_per_frame)
{
    DxrReflections::LampShadowCache cache{};
    DxrReflections::HybridInfo info{};
    float eye[3]{},origin[2]{-192,-192};
    uint32_t geometry[256]{};
    RS::Light lights[64]{};
    for (unsigned i=0;i<64;++i)
    {
        auto& l=lights[i];
        l.Flags=RS::LightFlags::Lamp;
        l.Color[0]=1.f;
        l.InverseRadius=0.125f;
        l.Position[0]=float(i+(i<8?1:i<32?18:26));
    }
    for (unsigned f=0;f<=64;++f)
    {
        cache.Prepare(info,lights,eye,origin,geometry,nullptr,f,1);
        CHECK(info.refresh==(f<64?1u:0u));
        CHECK(cache.mapped==(std::min)(f+1,64u));
        if (info.refresh) cache.Complete(0);
    }
    CHECK(cache.tiers[0]==8 && cache.tiers[1]==24 && cache.tiers[2]==32);
    std::swap(lights[2],lights[42]);
    auto old=cache.bindings[2];
    cache.Prepare(info,lights,eye,origin,geometry,nullptr,65,1);
    CHECK(info.refresh==0 && cache.bindings[42]==old);
    cache.Prepare(info,lights,eye,origin,geometry,nullptr,66,2);
    CHECK(cache.mapped==1 && info.refresh==1);
}

TEST(scene_lamp_cache_preserves_static_world_when_casters_move)
{
    DxrReflections::LampShadowCache cache{};
    DxrReflections::HybridInfo info{};
    float eye[3]{}, origin[2]{-192,-192};
    uint32_t geometry[256]{}, coarse[256]{};
    RS::Light lights[1]{};
    auto& l=lights[0];
    l.Flags=RS::LightFlags::Lamp;
    l.InverseRadius=0.125f;
    l.Color[0]=1.f;
    DxrScene::LampCaster casters[] = {{{9,0,0},{10,1,1},1u},{{0,0,9},{1,1,10},2u}};
    auto draw = [&](unsigned f, bool bounded=true, bool complete=true) {
        cache.Prepare(info,lights,eye,origin,geometry,bounded?nullptr:coarse,f,1u,casters);
        if (complete)
            for (unsigned j=0;j<2;++j) if (info.refresh&(1u<<j)) cache.Complete(j);
        return info.refresh;
    };
    CHECK(draw(0,true,false)==1u);
    CHECK(draw(1)==1u);
    ++casters[0].key;
    ++casters[1].key;
    CHECK(draw(2)==0u);
    casters[0].low[0]=8.f;
    CHECK(draw(3)==2u && cache.jobs[1].faces==1u);
    CHECK(draw(4)==0u);
    ++casters[0].key;
    CHECK(draw(5)==2u);
    CHECK(draw(6,false)==2u && cache.jobs[1].faces==63u);
    CHECK(draw(7)==2u && cache.jobs[1].faces==1u);
    CHECK(draw(11)==2u);
    ++geometry[8*16+7];
    CHECK(draw(12)==1u);
    l.Position[0]+=0.05f;
    CHECK(draw(13)==3u);
    l.HalfSpacing=0.25f;
    CHECK(draw(14)==0u && !cache.bindings[0]);
    l.HalfSpacing=0;
    for (auto flag:{RS::LightFlags::MovingSource,RS::LightFlags::Emergency,RS::LightFlags::Fill,
                   RS::LightFlags::Window,RS::LightFlags::FixedSource})
    {
        l.Flags=RS::LightFlags::Lamp|flag;
        CHECK(draw(15)==0u && !cache.bindings[0]);
    }
    l.Flags=RS::LightFlags::Fill|RS::LightFlags::OccludeFill;
    draw(16);
    CHECK(cache.bindings[0]!=0);
}

TEST(scene_lamp_budget_defers_updates_and_preserves_unchanged_faces)
{
    DxrReflections::LampShadowCache cache{};
    DxrReflections::HybridInfo info{};
    float eye[3]{}, origin[2]{-192,-192};
    uint32_t geometry[256]{};
    RS::Light lights[1]{};
    lights[0].Flags=RS::LightFlags::Lamp;
    lights[0].Color[0]=1;
    lights[0].InverseRadius=0.125f;
    DxrScene::LampCaster casters[] = {{{4,0,0},{5,1,1},1u},{{0,0,4},{1,1,5},2u}};
    auto draw=[&](unsigned frame) {
        cache.Prepare(info,lights,eye,origin,geometry,nullptr,frame,1,casters,{},8);
        for (unsigned j=0;j<2;++j) if (info.refresh&(1u<<j)) cache.Complete(j);
        return info.refresh;
    };
    CHECK(!draw(3) && !cache.bindings[0]);
    CHECK(draw(4)==1 && cache.fallbackFaces==2);
    CHECK(draw(5)==2 && cache.jobs[1].faces==17u);
    ++casters[1].key;
    CHECK(!draw(6) && cache.fallbackFaces==2 && !cache.overlays);
    CHECK(draw(7)==2 && cache.jobs[1].faces==16u && cache.overlays==1);
    CHECK(!draw(8) && !cache.fallbackFaces);
    CHECK(draw(9)==2 && cache.jobs[1].faces==17u);
}

TEST(scene_lamp_unscheduled_motion_requires_rays_only_on_affected_faces)
{
    DxrReflections::LampShadowCache cache{};
    DxrReflections::HybridInfo info{};
    float eye[3]{},origin[2]{-192,-192};
    uint32_t geometry[256]{};
    RS::Light lights[2]{};
    for (auto& l:lights)
    {
        l.Flags=RS::LightFlags::Lamp;
        l.Color[0]=1;
        l.InverseRadius=0.125f;
    }
    lights[1].Position[0]=1;
    DxrScene::LampCaster caster[] = {{{4,0,0},{5,1,1},1u}};
    cache.Prepare(info,lights,eye,origin,geometry,nullptr,0,1,caster);
    cache.Complete(0);
    cache.Complete(1);
    ++caster[0].key;
    cache.Prepare(info,lights,eye,origin,geometry,nullptr,1,1,caster);
    CHECK(cache.mapped==2 && cache.overlays==1 && cache.fallbackFaces==1);
    CHECK((cache.bindings[0]>>11)==1 && ((cache.bindings[0]>>7)&15u)==0);
    CHECK(info.lights[1]==2);
    cache.Complete(0);
    cache.Complete(1);
    ++caster[0].key;
    cache.Prepare(info,lights,eye,origin,geometry,nullptr,2,1,caster);
    CHECK(info.lights[1]==1 && info.refresh==2);
    CHECK((cache.bindings[1]>>11)==1 && ((cache.bindings[1]>>7)&15u)==0);
}

TEST(scene_raster_visibility_keeps_geometry_for_both_independent_cameras)
{
    const auto rays = RS::CameraProfile::Standalone;
    for (unsigned mode : {21u,22u})
    {
        CHECK(!RS::NeedsRasterGeometry(mode,rays,false));
        CHECK(RS::NeedsRasterGeometry(mode,rays | RS::RasterExperiment::RasterPrimary,false));
        CHECK(RS::NeedsRasterGeometry(mode,rays,true));
        CHECK(RS::NeedsRasterGeometry(mode,0,false));
    }
    CHECK(!RS::NeedsRasterGeometry(0,rays | RS::RasterExperiment::RasterPrimary,false));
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
