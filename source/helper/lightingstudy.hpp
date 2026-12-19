#pragma once

#include "renderer/archive.hpp"
#include "renderer/view.hpp"
#include <array>
#include <bit>

// Three camera cuts in a single static world. Only camera and light constants
// change after the first packet, so trajectory timings exclude mesh streaming.
namespace LightingStudy
{
    namespace RS = RenderScene;
    using RS::Archive::Require;
    constexpr uint32_t Shot = 64, Frames = 3*Shot, Width = 1280, Height = 720;
    constexpr uint32_t Lamps = 16;
    constexpr uint32_t Cube = 1, Pane = 2, Sign = 3;
    enum Texture : uint32_t { Concrete = 1, Red, Blue, Matte, Gloss, Glass, Neon };

    inline void Upload(RS::Writer& writer)
    {
        namespace G = RS::GeometryFlags;
        namespace I = RS::InstanceFlags;
        // Outward winding. Give every face a complete unit UV square.
        constexpr float corners[8][3]{
            {-1,-1,-1},{1,-1,-1},{1,1,-1},{-1,1,-1},
            {-1,-1, 1},{1,-1, 1},{1,1, 1},{-1,1, 1}};
        constexpr uint32_t faces[6][4]{
            {0,3,2,1},{4,5,6,7},{0,1,5,4},{1,2,6,5},{2,3,7,6},{3,0,4,7}};
        constexpr std::array<uint32_t,4> uv{0,0x3c00,0x3c003c00,0x3c000000};
        constexpr std::array<uint32_t,6> triangles{0,1,2,0,2,3};
        std::array<float,72> positions{};
        std::array<uint32_t,24> texcoords{};
        std::array<uint32_t,36> indices{};
        for (unsigned side=0; side<6; ++side)
        {
            for (unsigned v=0; v<4; ++v)
            {
                texcoords[4*side+v] = uv[v];
                for (unsigned k=0; k<3; ++k)
                    positions[(4*side+v)*3+k] = corners[faces[side][v]][k];
            }
            for (unsigned t=0; t<6; ++t) indices[6*side+t] = 4*side+triangles[t];
        }
        Require(writer.Mesh({Cube,24,36,G::HasUvs,0},
            {RS::Raw(positions),RS::Raw(indices),RS::Raw(texcoords)}),"box upload failed");
        constexpr std::array<float,12> quad{-1,0,-1, 1,0,-1, 1,0,1, -1,0,1};
        for (auto id : {Pane,Sign})
            Require(writer.Mesh({id,4,6,G::HasUvs | (id==Sign ? G::Emissive : 0u),0},
                {RS::Raw(quad),RS::Raw(triangles),RS::Raw(uv)}),"panel upload failed");
        // Legacy specular maps use green for gloss. Leave the walls eligible
        // for the broad dielectric path and the shop floor for glossy paths.
        uint32_t slot = 0;
        for (auto color : {0xffabababu,0xff4848c0u,0xffbc7840u,0xff000030u,0xff006555u,0xffeeeeeeu,0xff3090ffu})
        {
            std::array<uint32_t,16> pixels;
            pixels.fill(color);
            Require(writer.Texture({++slot,4,4,0},RS::Raw(pixels)),"lighting texture upload failed");
        }
        uint32_t owner = 0;
        auto place = [&](uint32_t mesh, float x,float y,float z, float w,float d,float h,
                         Texture color=Concrete, Texture finish=Matte)
        {
            RS::Instance item{};
            item.Id = mesh;
            item.Owner = ++owner;
            item.Transform[0][0] = w;
            item.Transform[1][1] = d;
            item.Transform[2][2] = h;
            item.Transform[0][3] = x;
            item.Transform[1][3] = y;
            item.Transform[2][3] = z;
            item.DiffuseTextureSlot = color;
            item.AlbedoRgb8 = 0xffffffu;
            if (mesh==Cube)
            {
                item.Flags = I::StaticArchitecture | (finish==Matte ? I::Masonry : 0u);
                item.MaterialSlots = finish << 16;
            }
            else if (mesh==Pane)
            {
                item.Flags = I::ThinGlass;
                Require(RS::SetPaneOptics(item,0.015f,1.5f),"pane setup failed");
            }
            else
            {
                item.Flags = I::Emissive | I::EmissiveOnly;
                item.Reserved = std::bit_cast<uint32_t>(5.f);
            }
            Require(writer.Place(item,false),"lighting instance failed");
        };
        // Garage. The far wall admits daylight through a 0.8 x 1.6 m slit.
        place(Cube,0,2,-0.1f,4.2f,5.2f,0.1f);
        place(Cube,0,2,4.1f,4.2f,5.2f,0.1f);
        place(Cube,0,-3.1f,2,4,0.1f,2);
        for (float side : {-1.f,1.f})
        {
            place(Cube,side*4.1f,2,2,0.1f,5.2f,2,side<0 ? Red : Blue);
            place(Cube,side*2.2f,7.1f,2,1.8f,0.1f,2);
        }
        place(Cube,0,7.1f,0.7f,0.4f,0.1f,0.7f);
        place(Cube,0,7.1f,3.5f,0.4f,0.1f,0.5f);
        place(Cube,-1.6f,3,0.6f,0.85f,0.65f,0.6f,Red);
        place(Cube,1.7f,4,0.8f,0.6f,0.7f,0.8f,Blue,Gloss);
        // Tunnel opening into a colonnaded underpass.
        place(Cube,20,10,-0.1f,6,14,0.1f);
        place(Cube,20,9,4.1f,6,13,0.1f);
        for (float side : {-1.f,1.f})
        {
            place(Cube,20+side*4.2f,2,2,0.2f,6,2);
            for (float y : {9.f,13.f,17.f,21.f})
                place(Cube,20+side*3.4f,y,2,0.4f,0.4f,2);
        }
        // Two shop bays, thin glass, luminous strips and a small bare emitter.
        place(Cube,40,4,-0.1f,9,9,0.1f,Concrete,Gloss);
        place(Cube,40,10,2,7,0.2f,2);
        place(Cube,40,7,4.1f,7,3,0.1f);
        for (float x : {34.f,40.f,46.f}) place(Cube,x,7,2,0.18f,3,2);
        for (float x : {37.f,43.f})
        {
            place(Pane,x,5,1.6f,2.8f,1,1.6f,Glass);
            place(Sign,x,4.9f,3.55f,2.6f,1,0.12f,Neon);
            place(Cube,x,7,0.6f,1.5f,0.7f,0.6f,x<40 ? Blue : Red);
        }
        place(Sign,40,3.9f,1.6f,0.14f,1,0.14f,Neon);
    }

    inline void Lights(RS::Writer& writer, uint32_t i)
    {
        namespace L = RS::LightFlags;
        for (uint32_t n=0; n<Lamps; ++n)
        {
            RS::Light light{};
            light.Position[0] = 33.f + 14.f*float(n)/float(Lamps-1);
            light.Position[1] = 3.5f;
            light.Position[2] = 3.f;
            light.InverseRadius = 0.1f;
            light.Flags = L::Lamp;
            light.Color[0] = n%2 ? 0.6f : 0.1f;
            light.Color[1] = 0.25f;
            light.Color[2] = n%2 ? 0.1f : 0.6f;
            Require(writer.Illuminate(light),"shop light failed");
        }
        RS::Light window{};
        window.Flags = L::Fill | L::Window | L::OccludeFill;
        window.Position[0] = window.Direction[0] = 37;
        window.Position[1] = 4.8f;
        window.Direction[1] = 5;
        window.Position[2] = window.Direction[2] = window.Pad[0] = 1.6f;
        window.OuterCos = 2.8f;
        window.InverseRadius = 0.125f;
        window.Color[0] = 1;
        window.Color[1] = 2;
        window.Color[2] = 3;
        Require(writer.Illuminate(window),"window light failed");
        if (i>=2*Shot+32 && i<2*Shot+56)
        {
            RS::Light beam{};
            beam.Flags = L::MovingSource | L::Spot | L::Lamp;
            beam.Position[0] = 36.f + 8.f*float(i-2*Shot-32)/23.f;
            beam.Position[1] = -1;
            beam.Position[2] = 0.8f;
            beam.InverseRadius = 1.f/12.f;
            beam.Direction[1] = 1;
            beam.OuterCos = 0.84f;
            beam.InnerCos = 0.96f;
            beam.HalfSpacing = 0.7f;
            beam.Color[0] = 9;
            beam.Color[1] = 8;
            beam.Color[2] = 6;
            Require(writer.Illuminate(beam),"moving beam failed");
        }
    }

    inline void Write(std::FILE* file, RS::Packet& packet)
    {
        RS::Writer writer(packet);
        RS::ViewSequence cameras;
        RS::Archive::Output stream(file);
        Require(stream.Begin(),"cannot write scene header");
        auto& f = writer.Begin(1,1,RS::CameraProfile::Standalone | RS::RasterExperiment::RasterPrimary);
        f.BlasBudgetMiB = RS::MinBlasBudgetMiB;
        f.Sampling = RS::CameraSampling::Interactive;
        f.SunDirection[1] = 0.8f;
        f.SunDirection[2] = 0.6f;
        Upload(writer);
        for (uint32_t i=0; i<Frames; ++i)
        {
            if (i) Require(writer.BeginUpdate(i+1)==&f,"scene update failed");
            const auto shot = i/Shot, local = i%Shot;
            f.Flags = RS::ReflectionFlags::Emissive |
                (local ? RS::ReflectionFlags::HistoryValid : RS::ReflectionFlags::ResetCache);
            const float t = local<16 ? 0.f : local>=31 ? 1.f : float(local-15)/16.f;
            const float x = 20.f*float(shot) + (shot==1 ? 0.f : 2*t-1);
            Require(cameras.Perspective(f,55,float(Width)/Height,0.1f,100,x,shot==1 ? 11*t-2 : -2,
                1.6f,0,-6),"lighting camera setup failed");
            f.SunIntensity = shot==2 ? 0.f : 4.f;
            for (int c=0; c<3; ++c)
            {
                f.SunColor[c] = 1.f-0.1f*c;
                f.AmbientColor[c] = shot==2 ? 0.01f : 0.06f;
                f.SkyZenithColor[c] = shot==2 ? 0.02f : 0.15f+0.15f*c;
                f.SkyHorizonColor[c] = shot==2 ? 0.03f : 0.6f+0.1f*c;
            }
            Lights(writer,i);
            Require(writer.Publish(21,local!=0),"lighting scene publication failed");
            RS::Archive::Validate(packet);
            auto bytes = RS::Archive::Encode(packet,Width,Height,i,i==0);
            Require(stream.Append(bytes),"cannot write lighting frame");
            packet.SeenSerial = packet.Serial;
            packet.Result = RS::Status::Ready;
        }
        Require(stream.Finish(),"cannot finish scene header");
    }
}
