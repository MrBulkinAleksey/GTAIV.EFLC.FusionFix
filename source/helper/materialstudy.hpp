#pragma once

#include "renderer/archive.hpp"
#include "renderer/materials.hpp"
#include "renderer/view.hpp"

// A self-contained producer. This intentionally uses only the public scene API.
namespace MaterialStudy
{
    namespace RS = RenderScene;
    using RS::Archive::Require;
    constexpr uint32_t Frames = 25, Width = 1280, Height = 720;

    inline void Upload(RS::Writer& writer)
    {
        // Weld the longitude seam and share both poles. Winding faces out.
        constexpr uint32_t slices = 96, stacks = 48;
        constexpr double pi = 3.141592653589793;
        std::vector<float> positions{0,0,1};
        std::vector<uint32_t> indices;
        for (uint32_t j=1; j<stacks; ++j)
        {
            const double polar = pi*j/stacks;
            for (uint32_t i=0; i<slices; ++i)
            {
                const double angle = 2*pi*i/slices;
                positions.insert(positions.end(),{float(std::sin(polar)*std::cos(angle)),
                    float(std::sin(polar)*std::sin(angle)),float(std::cos(polar))});
            }
        }
        const auto south = uint32_t(positions.size()/3);
        positions.insert(positions.end(),{0,0,-1});
        for (uint32_t i=0; i<slices; ++i)
        {
            const auto next = (i+1)%slices;
            indices.insert(indices.end(),{0u,1+i,1+next,south,south-slices+next,south-slices+i});
            for (uint32_t j=0; j<stacks-2; ++j)
            {
                const auto a = 1+j*slices+i, b = 1+j*slices+next;
                indices.insert(indices.end(),{a,a+slices,b,b,a+slices,b+slices});
            }
        }
        std::vector<uint32_t> normals;
        for (size_t i=0; i<positions.size(); i+=3)
            normals.push_back(RS::PackOctNormal(positions[i],positions[i+1],positions[i+2]));
        for (uint64_t id=1; id<=3; ++id)
            Require(writer.Mesh({id,south+1,uint32_t(indices.size()),RS::GeometryFlags::HasColors,0},
                {RS::Raw(positions),RS::Raw(indices),{},RS::Raw(normals)}),"sphere upload failed");

        const std::array<float,12> floor{-8,-8,0, 8,-8,0, 8,8,0, -8,8,0};
        const std::array<uint32_t,6> triangles{0,1,2,0,2,3};
        // Packed half2 coordinates from (0,0) to (8,8).
        const std::array<uint32_t,4> uv{0,0x4800,0x48004800,0x48000000};
        Require(writer.Mesh({4,4,6,RS::GeometryFlags::HasUvs,0},
            {RS::Raw(floor),RS::Raw(triangles),RS::Raw(uv)}),"floor upload failed");
        std::array<uint32_t,64*64> tile{};
        for (uint32_t y=0; y<64; ++y)
            for (uint32_t x=0; x<64; ++x)
                tile[y*64+x] = (x/32 == y/32) ? 0xffc7c2bc : 0xff675c53;
        Require(writer.Texture({1,64,64,1},RS::Raw(tile)),"floor texture upload failed");
    }

    inline void Write(std::FILE* file, RS::Packet& packet)
    {
        RS::Writer writer(packet);
        RS::ViewSequence cameras;
        RS::MaterialLibrary materials;
        Require(materials.SetSurface(1,0.12f,1,0.04f) && materials.SetSurface(2,0.28f,0,0.04f) &&
            materials.SetSurface(3,0.76f,0,0.04f) && materials.SetSurface(4,0.32f,0,0.04f),
            "material setup failed");
        RS::Archive::Output stream(file);
        Require(stream.Begin(),"cannot write scene header");
        for (uint32_t i=0; i<Frames; ++i)
        {
            auto& f = writer.Begin(1,i+1);
            f.BlasBudgetMiB = RS::MinBlasBudgetMiB;
            const float t = float(i)/float(Frames-1);
            if (i) f.Flags |= RS::ReflectionFlags::HistoryValid;
            Require(cameras.Perspective(f,45,float(Width)/Height,0.1f,100,0.6f*(t-1),-6,2.1f,0,-12),
                "camera setup failed");
            f.SunDirection[0] = -0.48f;
            f.SunDirection[1] = -0.64f;
            f.SunDirection[2] = 0.6f;
            f.SunIntensity = 2.5f;
            for (int c=0; c<3; ++c)
            {
                f.SunColor[c] = 1.f-0.09f*c;
                f.AmbientColor[c] = 0.09f+0.02f*c;
                f.SkyZenithColor[c] = 0.12f+0.18f*c;
                f.SkyHorizonColor[c] = 0.58f+0.08f*c;
            }
            RS::Light rim{};
            rim.Position[0] = 2.8f;
            rim.Position[1] = 1;
            rim.Position[2] = 2.2f;
            rim.InverseRadius = 0.2f;
            rim.Color[0] = 0.6f;
            rim.Color[1] = 1.6f;
            rim.Color[2] = 4;
            Require(writer.Illuminate(rim),"light setup failed");
            if (!i) Upload(writer);
            auto place = [&](uint32_t id, float x, float y, uint32_t rgb)
            {
                RS::Instance item{};
                item.Id = item.Owner = id;
                item.Flags = RS::InstanceFlags::StaticProp;
                item.AlbedoRgb8 = rgb;
                const bool floor = id==4;
                if (!floor) item.Surface = RS::SurfaceFlags::PbrMaps;
                for (int k=0; k<3; ++k) item.Transform[k][k] = floor ? 1.f : 0.85f;
                item.Transform[0][3] = x;
                item.Transform[1][3] = y;
                item.Transform[2][3] = floor ? 0.f : 0.85f;
                item.DiffuseTextureSlot = floor ? 1 : 0;
                Require(writer.Place(item,id==2),"instance placement failed");
            };
            place(2,0,1-t,0x2442da);
            place(1,-2,0,0xe5e5e5);
            place(3,2,0,0xb58135);
            place(4,0,0,0xffffff);
            materials.Apply(packet);
            Require(writer.Publish(21,i!=0),"scene publication failed");
            RS::Archive::Validate(packet);
            auto bytes = RS::Archive::Encode(packet,Width,Height,i,true);
            Require(stream.Append(bytes),"cannot write scene frame");
        }
        Require(stream.Finish(),"cannot finish scene header");
    }
}
