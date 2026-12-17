#pragma once

#include "renderer/archive.hpp"
#include "renderer/emission.hpp"
#include "renderer/sprites.hpp"
#include "renderer/view.hpp"
#include <bit>

// Three reflected panels and two translucent insets. Only the left filter
// separates an inset from the panel behind it.
namespace TransmissionStudy
{
    namespace RS = RenderScene;
    namespace Control = RS::EmissionControl;
    using RS::Archive::Require;
    constexpr uint32_t Frames = 5, Width = 1280, Height = 720;

    inline void Upload(RS::Writer& writer)
    {
        namespace G = RS::GeometryFlags;
        namespace I = RS::InstanceFlags;
        const std::array<float,12> quad{-1,0,-1, 1,0,-1, 1,0,1, -1,0,1};
        const std::array<uint32_t,6> indices{0,1,2,0,2,3};
        const std::array<uint32_t,4> uv{0,0x3c00,0x3c003c00,0x3c000000};
        Require(writer.Mesh({1,4,6,G::HasUvs,0},{RS::Raw(quad),RS::Raw(indices),RS::Raw(uv)}),"pane upload failed");
        Require(writer.Mesh({2,4,6,0,0},{RS::Raw(quad),RS::Raw(indices)}),"backing upload failed");
        for (uint32_t channel=0; channel<2; ++channel)
        {
            std::array<uint32_t,4> colours;
            colours.fill(0xffffffu | (channel << 24));
            Require(writer.Mesh({3+channel,4,6,G::HasUvs | G::HasColors | G::Emissive,0},
                {RS::Raw(quad),RS::Raw(indices),RS::Raw(uv),RS::Raw(colours)}),"emitter upload failed");
        }
        std::array<uint32_t,16> pixels;
        pixels.fill(0xffffffffu);
        Require(writer.Texture({1,4,4,0},RS::Raw(pixels)),"neutral texture failed");
        pixels.fill(0xffff3004u);
        Require(writer.Texture({2,4,4,0},RS::Raw(pixels)),"tint texture failed");
        pixels.fill(0x80ffffffu);
        Require(writer.Texture({3,4,4,0},RS::Raw(pixels)),"inset texture failed");

        auto place = [&](uint32_t mesh, uint32_t flags, uint32_t slot, float x, float y, float w, float h)
        {
            RS::Instance item{};
            item.Id = mesh;
            item.Flags = flags;
            item.DiffuseTextureSlot = slot;
            if (flags & I::ThinGlass)
                Require(RS::SetPaneOptics(item,0.012f,1.5f),"pane optics failed");
            item.AlbedoRgb8 = 0x080808;
            item.Transform[0][0] = w;
            item.Transform[1][1] = 1;
            item.Transform[2][2] = h;
            item.Transform[0][3] = x;
            item.Transform[1][3] = y;
            item.Transform[2][3] = 1.5f;
            if (flags & I::Emissive)
            {
                item.Owner = 1;
                item.Reserved = std::bit_cast<uint32_t>(-1.f);
                Require(Control::Bind(item,1),"emitter binding failed");
            }
            Require(writer.Place(item,false),"quad placement failed");
        };
        place(1,I::ThinGlass,1,0,0,3.2f,1.8f);
        place(2,I::StaticProp,0,0,1,6,4);
        // From the virtual eye at y=5 the sources are 12 units away.
        // Centre each filter on the corresponding reflected ray.
        place(1,I::ThinGlass,2,-2.2f,-6,1,2.1f);
        place(1,I::ThinGlass,2, 2.6f,-8,1,2.5f);
        constexpr auto emitter = I::Emissive | I::EmissiveOnly;
        place(3,emitter,1,-2.4f,-7,0.72f,1);
        place(4,emitter,1,0,-7,0.72f,1);
        place(3,emitter,1,2.4f,-7,0.72f,1);
        // Both insets sit 10.5 units from the virtual eye and cover the
        // central half of each panel in both dimensions.
        place(4,emitter,3,-2.1f,-5.5f,0.315f,0.4375f);
        place(4,emitter,3, 2.1f,-5.5f,0.315f,0.4375f);
    }

    inline void SetControls(RS::Writer& writer, uint32_t index)
    {
        Control::Gains gains{};
        gains[0] = 1;
        gains[1] = index == 1 ? 0.f : 1.f;
        Require(writer.SetEmission(1,gains,6.f),"control update failed");
    }

    inline void Sprites(RS::Writer& writer, RS::FrameData& frame, uint32_t index)
    {
        writer.ClearSprites();
        // Frames 4 and 5 split each rear glow into 31 coincident additive
        // samples. Compare the same 64 inputs with and without grouping.
        frame.Fx.DisabledOptimizations = index == 3 ? RS::PerfDisable::EmptySegments : 0u;
        const unsigned copies = index >= 3 ? 31u : 1u;
        for (float side : {-1.f,1.f})
        {
            for (unsigned j=0; j<2; ++j)
            {
                const bool front = (j == 0) != (index >= 2);
                const float d = front ? 10.5f : 12.f;
                const RS::Sprite source{{side*0.2f*d,5.f-d,1.5f-0.15f*d},
                    (front ? 0.016f : 0.035f)*d,{4,4,4},front ? 0.5f : 1.f/float(copies)};
                const unsigned count = front ? 1u : copies;
                for (unsigned n=0; n<count; ++n)
                    Require(writer.ReflectedSprite(source),"paired sprite upload failed");
            }
        }
        if (index == 1)
        {
            // The unlit centre panel still blocks the green flash behind it.
            Require(writer.ReflectedSprite({{0,-8,1.5f},0.5f,{0,6,0},1},0,0,0.1f),"hidden flash upload failed");
            Require(writer.ReflectedSprite({{0,-6,1.5f},0.35f,{6,1,0},1}),"foreground glow upload failed");
        }
    }

    inline void Write(std::FILE* file, RS::Packet& packet)
    {
        RS::Writer writer(packet);
        RS::ViewSequence cameras;
        RS::Archive::Output stream(file);
        Require(stream.Begin(),"cannot write scene header");
        auto& frame = writer.Begin(1,1);
        frame.BlasBudgetMiB = RS::MinBlasBudgetMiB;
        for (int c=0; c<3; ++c)
            frame.SkyHorizonColor[c] = frame.SkyZenithColor[c] = frame.AmbientColor[c] = 0.02f;
        Upload(writer);
        for (uint32_t i=0; i<Frames; ++i)
        {
            if (i)
            {
                Require(writer.BeginUpdate(i+1) == &frame,"scene update failed");
                frame.Flags |= RS::ReflectionFlags::HistoryValid;
            }
            Require(cameras.Perspective(frame,45,float(Width)/Height,0.1f,100,0,-5,1.5f,0,0),"camera setup failed");
            SetControls(writer,i);
            Sprites(writer,frame,i);
            Require(writer.Publish(21,i!=0),"scene publication failed");
            RS::Archive::Validate(packet);
            // After the baseline only frame constants change.
            auto bytes = RS::Archive::Encode(packet,Width,Height,i,i==0);
            Require(stream.Append(bytes),"cannot write scene frame");
            packet.SeenSerial = packet.Serial;
            packet.Result = RS::Status::Ready;
        }
        Require(stream.Finish(),"cannot finish scene header");
    }
}
