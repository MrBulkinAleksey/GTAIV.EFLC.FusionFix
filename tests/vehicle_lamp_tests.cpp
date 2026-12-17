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
