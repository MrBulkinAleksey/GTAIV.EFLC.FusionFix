#pragma once

#include "renderer/archive.hpp"
#include "renderer/materials.hpp"
#include "renderer/view.hpp"

// Private, little-endian staging format emitted by tools/import_gltf.py.
// Keep Python independent of the scene ABI, slot ranges and packet sizes.
namespace SceneImport
{
    namespace RS = RenderScene;
    using RS::Archive::Require;

    class Input
    {
        std::FILE* file;
    public:
        explicit Input(std::FILE* source) : file(source) {}
        void Read(void* dst, size_t bytes)
        {
            Require(std::fread(dst,1,bytes,file)==bytes,"truncated model data");
        }
        uint32_t Word()
        {
            uint32_t v;
            Read(&v,sizeof(v));
            return v;
        }
        float Scalar()
        {
            float v;
            Read(&v,sizeof(v));
            Require(std::isfinite(v),"nonfinite model value");
            return v;
        }
    };

    inline void Convert(std::FILE* source, std::FILE* dest, RS::Packet& packet)
    {
        Input input(source);
        Require(input.Word()==0x32474646u,"invalid model signature");
        const auto meshes = input.Word(), textures = input.Word(), lights = input.Word();
        constexpr auto closeCount = RS::TextureSlots(RS::DefaultBlasBudgetMiB,RS::TextureTier::Close);
        auto slot = [](uint32_t ordinal)
        {
            return ordinal <= closeCount ? RS::TextureBase(RS::TextureTier::Close)+ordinal :
                RS::TextureBase(RS::TextureTier::Detailed)+ordinal-closeCount;
        };
        Require(meshes && meshes<=RS::MaxInstances && lights<=RS::MaxLights &&
            textures<=closeCount+RS::TextureSlots(RS::DefaultBlasBudgetMiB,RS::TextureTier::Detailed),
            "model exceeds scene capacity");
        const float x = input.Scalar(), y = input.Scalar(), z = input.Scalar(), radius = input.Scalar();
        Require(radius>0,"invalid model bounds");
        std::array<float,3> sun, color;
        for (auto& v : sun) v = input.Scalar();
        for (auto& v : color) v = input.Scalar();
        std::vector<RS::Light> local(lights);
        for (auto& light : local)
        {
            for (auto& v : light.Position) v = input.Scalar();
            const auto range = input.Scalar();
            light.InverseRadius = 1.f/(range>0 ? range : 4.f*radius);
            for (auto& v : light.Color) v = input.Scalar();
            for (auto& v : light.Direction) v = input.Scalar();
            light.InnerCos = input.Scalar();
            light.OuterCos = input.Scalar();
            if (light.InnerCos>=0) light.Flags = RS::LightFlags::Spot;
        }

        RS::Writer writer(packet);
        RS::MaterialLibrary materials;
        RS::Archive::Output stream(dest);
        RS::ViewSequence cameras;
        std::vector<RS::Instance> items;
        Require(stream.Begin(),"cannot create imported archive");
        auto begin = [&]
        {
            auto& f = writer.Begin(1,stream.Count()+1);
            // Fit the enclosing sphere in a 45 degree vertical field of view.
            Require(cameras.Perspective(f,45,16.f/9,0.01f*radius,10.f*radius,
                x,y-2.85f*radius,z,0,0),"invalid import camera");
            f.MaxRayDistance = 10.f*radius;
            f.SunIntensity = 1.f;
            for (int c=0; c<3; ++c)
            {
                f.SunDirection[c] = sun[c];
                f.SunColor[c] = color[c];
                f.AmbientColor[c] = 0.09f+0.02f*c;
                f.SkyZenithColor[c] = 0.12f+0.18f*c;
                f.SkyHorizonColor[c] = 0.58f+0.08f*c;
            }
            for (const auto& light : local) Require(writer.Illuminate(light),"invalid local light");
        };
        uint32_t uploaded = 0;
        auto flush = [&]
        {
            // Keep staging ordinals until the corresponding texture upload.
            auto resident = [&](uint32_t i) { return i && i<=uploaded ? slot(i) : 0u; };
            for (auto item : items)
            {
                item.DiffuseTextureSlot = resident(item.DiffuseTextureSlot);
                item.MaterialSlots = resident(item.MaterialSlots & 65535u) |
                    (resident(item.MaterialSlots >> 16) << 16);
                Require(writer.Place(item,false),"too many placements");
            }
            materials.Apply(packet);
            Require(writer.Publish(21,false),"cannot publish imported scene");
            RS::Archive::Validate(packet);
            auto bytes = RS::Archive::Encode(packet,1280,720,stream.Count(),true);
            Require(stream.Append(bytes),"import exceeds archive or disk capacity");
        };
        begin();
        for (uint32_t id=1; id<=meshes; ++id)
        {
            const auto vertices = input.Word(), indices = input.Word(), copies = input.Word();
            const auto texture = input.Word(), tint = input.Word();
            const auto normal = input.Word(), packed = input.Word(), flags = input.Word();
            const bool masked = flags & 1u, smooth = flags & 2u;
            Require(normal<=textures && packed<=textures && flags<=3 &&
                (texture || !(normal || packed || masked)),"invalid material slots");
            const auto rough = input.Scalar(), metal = input.Scalar();
            RS::Geometry g{id,vertices,indices,texture ? RS::GeometryFlags::HasUvs : 0u,0};
            if (normal) g.Flags |= RS::GeometryFlags::Tangents;
            if (smooth) g.Flags |= RS::GeometryFlags::HasColors;
            if (masked) g.Flags |= RS::GeometryFlags::Cutout;
            Require(copies && copies<=RS::MaxInstances-items.size() && texture<=textures &&
                vertices && indices && !(indices%3) && sizeof(g)+RS::GeometryPayload(g)<=RS::GeometryCapacity &&
                materials.SetSurface(id,rough,metal,0.04f),"invalid imported primitive");
            std::vector<RS::Instance> placements(copies);
            for (auto& item : placements)
            {
                for (auto& row : item.Transform) for (auto& v : row) v = input.Scalar();
                item.Id = id;
                item.Flags = RS::InstanceFlags::StaticProp;
                item.Surface = masked ? 0u : RS::SurfaceFlags::Opaque;
                if (normal || packed || smooth) item.Surface |= RS::SurfaceFlags::PbrMaps;
                item.MaterialSlots = normal | (packed << 16);
                // Zero is the ABI sentinel for missing albedo.
                item.AlbedoRgb8 = tint ? tint : 0x010101u;
                if (texture)
                {
                    item.DiffuseTextureSlot = texture;
                    item.Surface |= RS::SurfaceFlags::Tint;
                    item.Tint = tint;
                }
            }
            std::vector<float> positions(vertices*3);
            std::vector<uint32_t> faces(indices), uv(texture ? vertices : 0), normals(smooth ? vertices : 0);
            input.Read(positions.data(),positions.size()*sizeof(float));
            for (auto v : positions) Require(std::isfinite(v),"invalid vertex");
            input.Read(faces.data(),faces.size()*sizeof(uint32_t));
            if (texture) input.Read(uv.data(),uv.size()*sizeof(uint32_t));
            if (smooth)
            {
                std::vector<float> xyz(vertices*3);
                input.Read(xyz.data(),xyz.size()*sizeof(float));
                for (uint32_t j=0; j<vertices; ++j)
                {
                    const auto* n = xyz.data()+3*j;
                    const float lengthSq = n[0]*n[0]+n[1]*n[1]+n[2]*n[2];
                    Require(std::isfinite(lengthSq) && lengthSq>1e-16f,"invalid vertex normal");
                    normals[j] = RS::PackOctNormal(n[0],n[1],n[2]);
                }
            }
            RS::MeshView data{RS::Raw(positions),RS::Raw(faces),RS::Raw(uv),RS::Raw(normals)};
            if (!writer.Mesh(g,data))
            {
                flush();
                begin();
                Require(writer.Mesh(g,data),"mesh exceeds packet capacity");
            }
            for (auto& item : placements)
            {
                item.Owner = uint32_t(items.size()+1);
                items.push_back(item);
            }
        }
        for (uint32_t i=1; i<=textures; ++i)
        {
            RS::TextureRecord record{slot(i),input.Word(),input.Word(),input.Word()};
            Require(record.Flags<=1 && RS::ValidTexture(record,packet.Frame.BlasBudgetMiB),"invalid texture dimensions");
            std::vector<uint8_t> pixels(record.Width*record.Height*4);
            input.Read(pixels.data(),pixels.size());
            if (!writer.Texture(record,RS::Raw(pixels)))
            {
                flush();
                begin();
                Require(writer.Texture(record,RS::Raw(pixels)),"texture exceeds packet capacity");
            }
            uploaded = i;
        }
        Require(std::fgetc(source)==EOF && !std::ferror(source),"unexpected model data");
        flush();
        Require(stream.Finish(),"cannot finish imported archive");
    }
}
