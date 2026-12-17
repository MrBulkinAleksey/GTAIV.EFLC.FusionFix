#pragma once

#include "writer.hpp"
#include <cmath>
#include <unordered_map>
#include <vector>
#include <utility>

namespace RenderScene
{
    // Match texture contents, since the same slot can hold a different texture
    // after streaming. Mesh IDs are scoped to one producer's scene.
    inline uint64_t TextureKey(const TextureRecord& t, Bytes rgba)
    {
        uint64_t key = 14695981039346656037ull;
        for (auto v : {t.Width,t.Height,t.Flags}) key = (key^v)*1099511628211ull;
        for (auto b : rgba) key = (key^std::to_integer<uint8_t>(b))*1099511628211ull;
        return key;
    }

    class MaterialLibrary
    {
        struct Replacement { uint32_t width, height; std::vector<uint8_t> pixels; };
        std::unordered_map<uint64_t,uint32_t> surfaces;
        std::unordered_map<uint64_t,Replacement> textures;

    public:
        bool SetSurface(uint64_t id, float roughness, float metallic, float specular)
        {
            auto valid = [](float x) { return x >= 0.f && x <= 1.f; };
            if (!valid(roughness) || !valid(metallic) || !valid(specular)) return false;
            auto pack = [](float x) { return 1u+uint32_t(std::lround(254.f*x)); };
            surfaces[id] = pack(roughness) | (pack(metallic)<<8u) | (pack(specular)<<16u);
            return true;
        }

        // A PBR override has no procedural profile. Its upper five bits
        // encode a separate film roughness, with zero reserved for defaults.
        bool SetCoatedSurface(uint64_t id, float roughness, float metallic, float specular, float film)
        {
            if (!(film >= 0.f && film <= 1.f) || !SetSurface(id,roughness,metallic,specular)) return false;
            surfaces[id] |= (1u+uint32_t(std::lround(30.f*film)))<<27u;
            return true;
        }

        bool SetTexture(uint64_t key, uint32_t width, uint32_t height, std::vector<uint8_t> rgba)
        {
            if (!width || !height || width > TextureSide(TextureTier::Close) ||
                height > TextureSide(TextureTier::Close) || rgba.size() != width*height*4) return false;
            textures[key] = {width,height,std::move(rgba)};
            return true;
        }

        // Apply to a newly decoded or authored packet, before admission and
        // opacity-map generation. Never patch a live producer's shared mapping.
        void Apply(Packet& p) const
        {
            if (p.InstanceCount > MaxInstances || p.TextureBytes > TextureCapacity) return;
            if (!surfaces.empty())
                for (uint32_t i=0; i<p.InstanceCount; ++i)
                {
                    auto& instance = p.Instances[i];
                    if ((instance.Flags & InstanceFlags::Emissive) || ClosedMedium(instance)) continue;
                    if (auto match = surfaces.find(instance.Id); match != surfaces.end())
                    {
                        instance.Surface |= SurfaceFlags::Pbr;
                        instance.Reserved = match->second;
                        if (match->second>>27u) instance.Flags |= MaterialTraits::Clearcoat;
                    }
                }
            if (textures.empty()) return;
            size_t pos = 0;
            while (pos < p.TextureBytes)
            {
                TextureRecord t;
                if (sizeof(t) > p.TextureBytes-pos) return;
                std::memcpy(&t,p.TextureData+pos,sizeof(t));
                pos += sizeof(t);
                const uint64_t payload = TexturePayloadBytes(t);
                if (!ValidTexture(t,p.Frame.BlasBudgetMiB) || payload > p.TextureBytes-pos) return;
                auto* dst = p.TextureData+pos;
                const size_t size = size_t(payload);
                if (!(t.Flags & TextureFlags::FormatMask))
                {
                    auto match = textures.find(TextureKey(t,std::as_bytes(std::span(dst,size))));
                    if (match != textures.end() && match->second.width == t.Width && match->second.height == t.Height)
                        std::memcpy(dst,match->second.pixels.data(),size);
                }
                pos += size;
            }
        }
    };
}
