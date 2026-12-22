#include "check.hpp"
#include "vehicle_lamps.hpp"

namespace
{
    namespace Adapter = RayTracingSceneProtocol;
    namespace Flags = Adapter::LightFlags;

    Adapter::Light RearBeam(unsigned channel, float x)
    {
        Adapter::Light l{};
        l.Flags = Flags::Vehicle | Flags::Spot;
        l.Position[0] = x;
        l.Color[0] = 63.f;
        l.Color[1] = 6.3f;
        l.OuterCos = 0.017f;
        l.InnerCos = 0.707f;
        l.Pad[0] = float(2073u + channel);
        return l;
    }

    Adapter::VehicleLamps RearAnchors()
    {
        Adapter::VehicleLamps car{};
        car.ownerKey = 2073u;
        car.valid = 12u;
        car.positions[2] = {-0.75f,0,0};
        car.positions[3] = { 0.75f,0,0};
        return car;
    }
}

TEST(vehicle_lens_glass_uses_only_lamp_atlases_from_the_same_mesh_list)
{
    namespace I = Adapter::InstanceFlags;
    Adapter::VehicleMeshInfo model{};
    model.Add(I::ThinGlass,11,false,false);
    model.Add(I::VehicleLamp,0,false,false);
    CHECK(!model.skinned && !model.world && !model.LensGlass(I::ThinGlass,0));
    CHECK(!model.LensGlass(I::ThinGlass,11));
    model.Add(I::VehicleLamp,11,true,false);
    model.Add(I::VehicleLamp,11,false,false);
    model.Add(I::VehicleLamp,17,false,true);
    CHECK(model.skinned && model.world && model.lampTextures.size() == 2);
    CHECK(model.LensGlass(I::ThinGlass,11) && model.LensGlass(I::ThinGlass,17));
    CHECK(!model.LensGlass(I::ThinGlass,19) && !model.LensGlass(I::CarPaint,11));
    model = {};
    CHECK(!model.LensGlass(I::ThinGlass,11) && !model.skinned && !model.world);
}

TEST(map_light_volumes_never_create_a_reflected_sphere)
{
    for (unsigned flags : {0u,Flags::Spot,Flags::Spot | Flags::DxrContact,Flags::FixedSource})
    {
        Adapter::Light light{};
        light.Flags = Flags::Lamp | flags;
        light.Color[1] = 4.f;
        light.InverseRadius = 0.125f;
        Adapter::FinalizeLight(light);
        CHECK(light.Flags == flags);
        CHECK(light.Color[1] == 4.f && light.InverseRadius == 0.125f);
    }
}

TEST(rear_pair_stays_centred_across_motion_and_preserves_power)
{
    const Adapter::VehicleLamps cars[]{RearAnchors()};
    for (unsigned channel : {1u,6u})
        for (float x : {-0.02f,0.02f})
        {
            auto light = RearBeam(channel,x);
            Adapter::BindVehicleLamps(light,cars);
            Adapter::SetLightProperties(light);
            CHECK(light.Position[0] == 0.f && light.HalfSpacing == 0.75f);
            CHECK(light.Color[0] == 63.f && light.Color[1] == 6.3f);
            CHECK(!(light.Flags & Flags::AsymmetricBeam));
        }
}

TEST(single_rear_lamp_keeps_its_side_and_explicit_channels_override_cone_width)
{
    const Adapter::VehicleLamps cars[]{RearAnchors()};
    auto single = RearBeam(5u,0.7f);
    Adapter::BindVehicleLamps(single,cars);
    CHECK(single.Position[0] == 0.75f && single.HalfSpacing == 0.f);
    auto native = RearBeam(1u,-0.7f);
    native.OuterCos = 0.588f;
    Adapter::BindVehicleLamps(native,cars);
    CHECK(native.Position[0] == -0.75f && native.HalfSpacing == 0.f);
    auto pair = RearBeam(6u,-0.1f);
    pair.OuterCos = 0.588f;
    Adapter::BindVehicleLamps(pair,cars);
    CHECK(pair.Position[0] == 0.f && pair.HalfSpacing == 0.75f);
}

TEST(rear_pair_rejects_missing_anchors_and_unrelated_vehicles)
{
    Adapter::VehicleLamps cars[]{RearAnchors(),RearAnchors()};
    cars[0].valid = 4u;
    cars[1].ownerKey += 8u;
    auto light = RearBeam(6u,0.02f);
    Adapter::BindVehicleLamps(light,cars);
    CHECK(light.Position[0] == 0.02f && light.HalfSpacing == 0.f);
    auto front = RearBeam(2u,0.02f);
    front.Color[1] = front.Color[0];
    Adapter::SetLightProperties(front);
    CHECK(front.Flags & Flags::AsymmetricBeam);
}

TEST(indicator_spill_preserves_native_blink_intensity_without_dimming_beams)
{
    Adapter::Light lamp{};
    lamp.Flags = Flags::Vehicle | Flags::Spot;
    lamp.InverseRadius = 1.f/2.5f;
    for (float intensity : {24.f,5.92f})
    {
        lamp.Color[0] = intensity;
        lamp.Color[1] = intensity*0.5f;
        CHECK(Adapter::VehicleSpotGain(lamp,false) == 1.f);
    }
    CHECK(Adapter::VehicleSpotGain(lamp,true) == 2.4f);
    lamp.Pad[0] = 2073.f+2.f;
    CHECK(Adapter::VehicleSpotGain(lamp,false) == 2.4f);
    lamp.Pad[0] = 0.f;
    lamp.InverseRadius = 1.f/10.f;
    CHECK(Adapter::VehicleSpotGain(lamp,false) == 2.4f);
    lamp.InverseRadius = 1.f/4.f;
    lamp.Color[1] = lamp.Color[0]*0.1f;
    CHECK(Adapter::VehicleSpotGain(lamp,false) == 2.4f);
}

TEST(front_beam_uses_only_bodywork_below_and_in_front_of_the_lens)
{
    const Adapter::VehicleLamps::Point lens{0.63f,2.218f,0.261f};
    const std::array<float,3> other[]{
        {0.63f,2.10f,0.15f}, {0.63f,2.40f,0.35f}, {0.f,2.42f,0.11f},
        {0.63f,2.44f,-0.1f}, {0.63f,2.90f,0.12f}
    };
    CHECK(Adapter::FrontBeamClearance(lens,other) == 0.f);
    const std::array<float,3> bumper[]{{0.61f,2.30f,0.12f},{0.66f,2.37f,0.07f}};
    CHECK(std::abs(Adapter::FrontBeamClearance(lens,bumper)-0.0756f) < 0.0001f);
    const std::array<float,3> longLip[]{{0.63f,2.58f,0.18f}};
    CHECK(Adapter::FrontBeamClearance(lens,longLip) == 0.30f);
}

TEST(front_projection_preserves_pair_spacing_and_leaves_other_lights_in_place)
{
    Adapter::VehicleLamps cars[]{RearAnchors()};
    auto& car = cars[0];
    car.valid |= 0x13u;
    car.positions[0] = {-0.625f,0,0};
    car.positions[1] = { 0.625f,0,0};
    car.positions[4] = { 0.8f,0,0};
    car.frontOffset = {0,0.15f,0};
    auto pair = RearBeam(0u,0.f);
    pair.Color[1] = pair.Color[2] = pair.Color[0];
    pair.HalfSpacing = 0.6f;
    auto single = pair;
    const auto aperture = Adapter::BindVehicleLamps(pair,cars);
    CHECK(aperture.Position[1] == 0.f && aperture.HalfSpacing == 0.625f);
    CHECK(pair.Position[0] == 0.f && pair.Position[1] == 0.15f && pair.HalfSpacing == 0.625f);
    single.Pad[0] += 2.f;
    single.Position[0] = 0.6f;
    Adapter::BindVehicleLamps(single,cars);
    CHECK(single.Position[0] == 0.625f && single.Position[1] == 0.15f && single.HalfSpacing == 0.f);
    auto rear = RearBeam(6u,0.f);
    Adapter::BindVehicleLamps(rear,cars);
    CHECK(rear.Position[1] == 0.f && rear.HalfSpacing == 0.75f);
    auto indicator = RearBeam(0u,0.7f);
    indicator.Color[1] = 30.f;
    Adapter::BindVehicleLamps(indicator,cars);
    CHECK(indicator.Position[0] == 0.8f && indicator.Position[1] == 0.f);
    CHECK(car.positions[0].y == 0.f && car.positions[1].y == 0.f);
}

TEST(camera_headlights_use_lamp_spacing_direction_and_range)
{
    Adapter::Billboard sprites[2]{};
    const float eye[3]{};
    auto light = RearBeam(6,0.f);
    light.Position[1] = 100.f;
    light.Direction[1] = -1.f;
    light.HalfSpacing = 0.75f;
    CHECK(!Adapter::HeadlightSprites(light,eye,sprites));
    light.Color[0] = light.Color[1] = light.Color[2] = 3.f;
    CHECK(Adapter::HeadlightSprites(light,eye,sprites) == 2);
    CHECK(sprites[0].Position[0] == -0.75f && sprites[1].Position[0] == 0.75f);
    CHECK(sprites[0].Position[1] < light.Position[1]);
    CHECK(sprites[0].Flags & Adapter::BillboardFlags::Atmospheric);
    const auto combined = sprites[0].Opacity+sprites[1].Opacity;

    auto rotated = light;
    rotated.Position[0] = -100.f;
    rotated.Position[1] = 0.f;
    rotated.Direction[0] = 1.f;
    rotated.Direction[1] = 0.f;
    CHECK(Adapter::HeadlightSprites(rotated,eye,sprites) == 2);
    CHECK(sprites[0].Position[1] == -0.75f && sprites[1].Position[1] == 0.75f);
    CHECK(sprites[0].Position[0] == sprites[1].Position[0] && sprites[0].Position[0] > rotated.Position[0]);

    light.HalfSpacing = 0.f;
    CHECK(Adapter::HeadlightSprites(light,eye,sprites) == 1);
    CHECK(sprites[0].Opacity == combined && combined > 0.f);
    light.Flags |= Flags::Fill;
    CHECK(!Adapter::HeadlightSprites(light,eye,sprites));
    light.Flags &= ~Flags::Fill;
    light.Direction[1] = 1.f;
    CHECK(!Adapter::HeadlightSprites(light,eye,sprites));
    light.Direction[1] = -1.f;
    light.Position[1] = 50.f;
    CHECK(!Adapter::HeadlightSprites(light,eye,sprites));
    light.Position[1] = 300.f;
    CHECK(Adapter::HeadlightSprites(light,eye,sprites) == 1);
    CHECK(sprites[0].Radius > 0.18f && sprites[0].Opacity > 0.f && sprites[0].Opacity < combined);
}

TEST(emergency_sprite_requires_matching_flash_and_preserves_native_coverage)
{
    Adapter::Light l{};
    l.Flags = Flags::Emergency;
    l.Position[2] = 2.f;
    l.Color[2] = 16.f;
    l.Color[0] = 2.f;
    const float bulb[3]{0.4f,0.f,1.f};
    Adapter::Sprite s{};
    CHECK(!Adapter::EmergencySprite(bulb,{}, {},s));
    CHECK(Adapter::EmergencySprite(bulb,{&l,1},{},s));
    CHECK(s.Position[2] == 1.f && s.Color[2] == 8.f && s.Color[0] == 1.f);
    CHECK(!Adapter::EmergencySprite(bulb,{&l,1},{&s,1},s));
    l.Position[0] = 5.f;
    CHECK(!Adapter::EmergencySprite(bulb,{&l,1},{},s));
    l.Position[0] = 0.f;
    l.Flags = Flags::Vehicle;
    CHECK(!Adapter::EmergencySprite(bulb,{&l,1},{},s));
}
