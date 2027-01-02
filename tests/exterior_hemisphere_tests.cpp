#include "check.hpp"
#include "exterior_hemisphere.hpp"
#include "sky_view.hpp"

TEST(physical_sky_reuses_only_tables_with_unchanged_inputs)
{
    using Update = GtaIV::SkyUpdate;
    constexpr GtaIV::SkyViewInputs last{0.25f, 1.f, {1.f,2.f,3.f}, {2.f,3.f,4.f,5.f}, false};
    CHECK(last.Plan(last,1,1.f,299,true) == Update::Reuse);
    CHECK(last.Plan(last,2,1.f,299,false) == Update::Reuse);
    CHECK(last.Plan(last,3,1.f,299,true) == Update::All);
    CHECK(last.Plan(last,1,1.f,300,true) == Update::All);
    CHECK(last.Plan(last,1,-1.f,1,true) == Update::All);

    auto current = last;
    current.horizonPalette = true;
    CHECK(current.Plan(last,1,1.f,1,true) == Update::View);
    CHECK(current.Plan(last,1,1.f,1,false) == Update::SideAndView);
    current = last;
    current.colour[2] += 0.001f;
    CHECK(current.Plan(last,1,1.f,1,true) == Update::View);
    current = last;
    current.azimuth[3] += 0.001f;
    CHECK(current.Plan(last,1,1.f,1,true) == Update::View);
    current = last;
    current.sunHeight += 0.000001f;
    CHECK(current.Plan(last,1,1.f,1,true) == Update::SideAndView);
    current = last;
    current.haze = 1.01f;
    CHECK(current.Plan(last,1,1.f,1,true) == Update::SideAndView);
    current.haze = 1.03f;
    CHECK(current.Plan(last,1,1.f,1,true) == Update::All);
}

TEST(vehicle_clouds_have_one_owner_across_half_rate_environment_updates)
{
    using Map = GtaIV::ExteriorHemisphere;
    CHECK(!Map::HasVehicleClouds(1,0,false,true));
    CHECK(Map::HasVehicleClouds(30,30,false,true));
    CHECK(Map::HasVehicleClouds(31,30,false,true));
    CHECK(Map::HasVehicleClouds(32,30,false,true));
    CHECK(!Map::HasVehicleClouds(33,30,false,true));
    CHECK(!Map::HasVehicleClouds(30,31,false,true));
    CHECK(!Map::HasVehicleClouds(31,30,true,true));
    CHECK(!Map::HasVehicleClouds(31,30,false,false));
    // Replacing the map without a successful composite clears its stamp.
    CHECK(!Map::HasVehicleClouds(31,0,false,true));
}

TEST(ray_clouds_cover_the_whole_dome_after_a_cut_and_update_each_tile_once)
{
    using Update = GtaIV::RayCloudUpdate;
    const auto cold = Update::Plan(1536,512,7,false,960,540);
    CHECK(!cold.x && !cold.y && cold.extent == 1536);
    CHECK(cold.Upscale() && cold.width == 768 && cold.height == 540);
    for (unsigned size : {512u,768u,1024u,1536u})
    {
        const unsigned tile = size >= 1024 ? 512 : 256;
        const unsigned side = size / tile;
        unsigned written = 0;
        for (unsigned f = 5; f < 5 + side * side; ++f)
        {
            const auto update = Update::Plan(size,tile,f,true,960,540);
            CHECK(!update.Upscale() && update.extent == tile);
            CHECK(update.x + tile <= size && update.y + tile <= size);
            CHECK(update.x % tile == 0 && update.y % tile == 0);
            written |= 1u << (update.x / tile + side * (update.y / tile));
        }
        CHECK(written == (1u << (side * side)) - 1);
    }
    const auto small = Update::Plan(1536,512,8,true,640,400);
    CHECK(small.Upscale() && small.width == 512 && small.height == 400);
    CHECK(small.x == 1024 && small.y == 1024);
    CHECK(!Update::Plan(768,512,0,true,640,400).extent);
    CHECK(!Update::Plan(768,256,0,true,640,0).extent);
}

TEST(undersampled_cloud_tiles_share_boundary_rays_and_preserve_light_directions)
{
    using Update = GtaIV::RayCloudUpdate;
    constexpr unsigned size = 1536, tile = 512;
    const auto closeUV = [](float a, float b) { return std::abs(a - b) < 2e-7f; };
    for (unsigned rows : {2u, 225u, 400u, 511u})
    {
        float previous = 0.f;
        for (unsigned row = 0; row < 3; ++row)
        {
            const auto update = Update::Plan(size,tile,3*row,true,640,rows);
            const auto u = update.MapAxis(update.x,update.width,size);
            const auto v = update.MapAxis(update.y,update.height,size);
            CHECK(u.inset == 0.f && u.LightUV(0.5f) == 0.5f);
            const auto ray = [&](float uv) { return v.origin + uv * v.span; };
            CHECK(closeUV(ray(0.5f / rows),previous));
            previous = ray(1.f - 0.5f / rows);
            for (unsigned y = 0; y < tile; ++y)
            {
                const float source = v.LightUV((y + 0.5f) / tile);
                CHECK(source >= 0.5f / rows && source <= 1.f - 0.5f / rows);
                CHECK(closeUV(ray(source),(update.y + y + 0.5f) / size));
            }
        }
        CHECK(closeUV(previous,1.f));
    }
    const auto seed = Update::Plan(size,tile,0,false,640,400);
    CHECK(seed.MapAxis(0,400,size).inset == 0.f);
    const auto tiny = Update::Plan(size,tile,0,true,640,1);
    CHECK(tiny.MapAxis(0,1,size).inset == 0.f);
}

TEST(exterior_capture_checks_depth_where_colour_filters_multiple_source_texels)
{
    using Sky = GtaIV::ExteriorHemisphere;
    CHECK(Sky::DepthFootprintSide(256,256) == 0.f);
    CHECK(Sky::DepthFootprintSide(512,256) == 512.f);
    CHECK(Sky::DepthFootprintSide(768,256) == 0.f);
    CHECK(Sky::DepthFootprintSide(1024,256) == 1024.f);
    CHECK(Sky::DepthFootprintSide(384,256) == 384.f);
    // Compare with the exact source position of every destination centre.
    for (unsigned target = 1; target <= 32; ++target)
        for (unsigned source = target; source <= target * 5; ++source)
        {
            bool aligned = true;
            for (unsigned x = 0; x < target; ++x)
                if (((2*x+1)*source) % (2*target) != target) aligned = false;
            CHECK(Sky::DepthFootprintSide(source,target) == (aligned ? 0.f : float(source)));
        }
}

TEST(exterior_hemisphere_recovers_the_camera_and_orients_clouds)
{
    // Captured exterior view. Its near-plane perspective covers only
    // a narrow cone, while the reflection target covers the whole sky.
    const float view[4][4] = {
        {-1,0,0,0}, {0,1,0,0}, {0,0,-1,0}, {-960.995f,899.562f,-497.006f,1}
    };
    GtaIV::ExteriorHemisphere sky;
    CHECK(sky.Read(view));
    CHECK(sky.origin[0]==view[3][0] && sky.origin[1]==view[3][1]);
    CHECK(std::abs(sky.origin[2]-14.994f)<0.0001f);
    const float nearby[]{-961,900,15}, remote[]{-961,900,65};
    CHECK(sky.NearEye(nearby));
    CHECK(!sky.NearEye(remote));
    const float boundary[]{sky.origin[0]+16.f,sky.origin[1],sky.origin[2]};
    const float outside[]{boundary[0],boundary[1],boundary[2]+0.25f};
    CHECK(sky.NearEye(boundary));
    CHECK(!sky.NearEye(outside));
    float u=0.5f, v=0.5f;
    sky.WorldUV(u,v);
    CHECK(u==0.5f && v==0.5f);
    u=0.75f;
    v=0.125f;
    sky.WorldUV(u,v);
    CHECK(u==0.25f && v==0.875f);
}

TEST(exterior_cloud_direction_round_trips_through_the_dxr_capture)
{
    float view[4][4] = {
        {0.6f,0.8f,0,0}, {0.8f,-0.6f,0,0}, {0,0,-1,0}, {0,0,-512,1}
    };
    GtaIV::ExteriorHemisphere sky;
    CHECK(sky.Read(view));
    // EnvironmentSky projects a world direction into the native map.
    // The cloud pass must reconstruct that direction at the same texel.
    constexpr float x=0.48f, y=-0.64f, z=0.6f;
    float u=0.5f+0.5f*(sky.basis[0]*x+sky.basis[1]*y)/(1.f+z);
    float v=0.5f+0.5f*(sky.basis[2]*x+sky.basis[3]*y)/(1.f+z);
    sky.WorldUV(u,v);
    const float a=2.f*u-1.f, b=2.f*v-1.f, r2=a*a+b*b;
    CHECK(std::abs(2.f*a/(1.f+r2)-x)<0.00001f);
    CHECK(std::abs(2.f*b/(1.f+r2)-y)<0.00001f);
    CHECK(std::abs((1.f-r2)/(1.f+r2)-z)<0.00001f);
    view[2][2]=1.f;
    CHECK(!sky.Read(view));
    view[2][2]=-1.f;
    view[1][0]=0.f;
    CHECK(!sky.Read(view));
}

TEST(reflected_clouds_prefer_visible_water_and_bound_age_even_across_wrap)
{
    GtaIV::RayCloudHistory h{};
    unsigned start=~0u-8;
    h.Commit(start,false,0,0.2f,1.f,0.f);
    CHECK(h.Discontinuous(0.7f,1.f,0.f));
    CHECK(!h.Discontinuous(0.25f,1.f,0.f));
    CHECK(h.Pick(start+2,3,1,0,0,1,0,0,2,true,false)==5);
    for (unsigned i=1;i<=200;++i)
    {
        unsigned now=start+i*2;
        unsigned index=h.Pick(now,3,i%2 ? 1.f : -1.f,0,0,1,0,0,2,true,true);
        h.Commit(now,true,index,0.2f,1.f,0.f);
        for (auto time : h.stamp) CHECK(now-time<36);
    }
}
