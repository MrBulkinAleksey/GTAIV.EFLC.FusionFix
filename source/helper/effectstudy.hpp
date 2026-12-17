#pragma once

#include "renderer/archive.hpp"
#include "renderer/view.hpp"

// Fixed camera, stable membership and per-frame RGBA uploads. No host assets.
namespace EffectStudy
{
    namespace RS = RenderScene;
    using RS::Archive::Require;
    constexpr uint32_t Frames = 17, Width = 1280, Height = 720;
    constexpr uint32_t Sprites = 96, FloorChange = Frames/2;

    inline void Floor(RS::Writer& writer)
    {
        const std::array<float,12> positions{-8,-8,0, 8,-8,0, 8,8,0, -8,8,0};
        const std::array<uint32_t,6> indices{0,1,2,0,2,3};
        const std::array<uint32_t,4> uv{0,0x4800,0x48004800,0x48000000};
        Require(writer.Mesh({1,4,6,RS::GeometryFlags::HasUvs,0},
            {RS::Raw(positions),RS::Raw(indices),RS::Raw(uv)}),"floor upload failed");
        RS::Instance item{};
        item.Id = item.Owner = 1;
        item.Flags = RS::InstanceFlags::StaticProp;
        item.AlbedoRgb8 = 0xffffff;
        for (int k=0; k<3; ++k) item.Transform[k][k] = 1;
        item.DiffuseTextureSlot = 1;
        Require(writer.Place(item,false),"floor placement failed");
    }

    inline void Effects(RS::Writer& writer, uint32_t frame)
    {
        std::array<uint32_t,64*64> pixels;
        if (!frame || frame == FloorChange)
        {
            for (uint32_t y=0; y<64; ++y)
                for (uint32_t x=0; x<64; ++x)
                    pixels[y*64+x] = (x/32 == y/32) ? (frame ? 0xff5485cf : 0xffcf8554) : 0xff363636;
            Require(writer.Texture({1,64,64,RS::TextureFlags::Srgb},RS::Raw(pixels)),"floor texture failed");
        }
        for (uint32_t y=0; y<64; ++y)
            for (uint32_t x=0; x<64; ++x)
                pixels[y*64+x] = (x+64-frame*3)%64 < 3 ? 0xffffffff : 0xff301810;
        Require(writer.Texture({2,64,64,RS::TextureFlags::Srgb},RS::Raw(pixels)),"panel texture failed");

        // Submit the two rear triangles first, so depth ordering is observable.
        constexpr RS::EffectCorner corners[]{
            {{-2,0,1},0}, {{2,0,1},0x3c00}, {{2,0,-1},0x3c003c00}, {{-2,0,-1},0x3c000000}};
        for (unsigned j=1; j<=2; ++j)
        {
            RS::Billboard b{};
            b.Flags = RS::BillboardFlags::Triangle | RS::BillboardFlags::RequireTexture;
            b.TextureSlot = 2;
            b.Position[2] = 1.2f;
            b.Radius = 2.24f;
            b.Opacity = -0.95f;
            for (unsigned k=0; k<3; ++k)
            {
                b.Color[k] = 1;
                b.Corners[k] = corners[k ? j+k-1 : 0];
                b.Colors[k] = 0xffffffff;
            }
            Require(writer.Effect(b),"panel submission failed");
        }
        // Three fans overlap at the centre. The final blue fan starts at index
        // 64 in depth order and disappears if a tile keeps only 64 entries.
        for (uint32_t j=0; j<Sprites; ++j)
        {
            RS::Billboard b{};
            b.Position[1] = -0.4f;
            b.Position[2] = 1.2f;
            b.Size[0] = 0.9f;
            b.Size[1] = 0.065f;
            b.Radius = 0.91f;
            b.Color[j/32] = 1;
            b.Opacity = 0.025f;
            b.Rotation = (j/32)*1.04719755f + (float(j%32)-15.5f)*0.008f;
            Require(writer.Effect(b),"sprite submission failed");
        }
    }

    inline void Write(std::FILE* file, RS::Packet& packet)
    {
        RS::Archive::Output stream(file);
        Require(stream.Begin(),"cannot write scene header");
        RS::Writer writer(packet);
        RS::ViewSequence cameras;
        auto& f = writer.Begin(1,1);
        f.BlasBudgetMiB = RS::MinBlasBudgetMiB;
        f.SunIntensity = 2;
        for (int c=0; c<3; ++c)
        {
            f.SunColor[c] = 1;
            f.AmbientColor[c] = 0.1f;
            f.SkyZenithColor[c] = 0.12f+0.18f*c;
            f.SkyHorizonColor[c] = 0.58f+0.08f*c;
        }
        Floor(writer);
        for (uint32_t i=0; i<Frames; ++i)
        {
            if (i)
            {
                Require(writer.BeginUpdate(i+1) == &f,"scene update failed");
                f.Flags |= RS::ReflectionFlags::HistoryValid;
            }
            Require(cameras.Perspective(f,45,float(Width)/Height,0.1f,100,0,-6,2.1f,0,-12),
                "camera setup failed");
            Effects(writer,i);
            Require(writer.Publish(21,i!=0),"scene publication failed");
            RS::Archive::Validate(packet);
            auto bytes = RS::Archive::Encode(packet,Width,Height,i,true);
            Require(stream.Append(bytes),"cannot write scene frame");
            // The archive is the only consumer and has copied all payloads.
            packet.SeenSerial = packet.Serial;
            packet.Result = RS::Status::Ready;
        }
        Require(stream.Finish(),"cannot finish scene header");
    }
}
