#pragma once

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace GtaIV
{
    // Owned by the render thread. A reset on the main thread only advances
    // the generation, so it cannot clear a table in use by a draw hook.
    class ShaderIdentityCache
    {
    public:
        struct Identity
        {
            uint32_t number = 0;
            bool vehicleGlass = false;
        };

        template<class Read>
        Identity Lookup(const void* shader, bool pixel, uint32_t generation, Read read)
        {
            if (!shader) return {};
            if (generation != current)
            {
                known.clear();
                current = generation;
            }
            if (auto it = known.find(shader); it != known.end())
            {
                if (it->second.pixel == pixel) return it->second.id;
                known.erase(it);
            }

            uint32_t size = 0;
            if (!read(nullptr,&size) || !size || size%sizeof(uint32_t)) return {};
            code.resize(size/sizeof(uint32_t));
            const auto expected = size;
            // A driver error is not an unmarked shader. Leave it uncached
            // so the next draw can recover its motion or glass path.
            if (!read(code.data(),&size) || size != expected) return {};
            Identity id;
            for (std::size_t i = 0; i + 3 < code.size(); ++i)
            {
                // FusionShaders def and the independent c199 marker on
                // forward vehicle glass can occur in either order.
                if (!id.number && code[i] == 0x69737546 && code[i+1] == 0x68536E6F && code[i+2] == 0x72656461)
                    id.number = code[i+3];
                if (pixel && code[i] == 0x3f59999a && code[i+1] == 0x3f200000 &&
                    code[i+2] == 0xbe800000 && code[i+3] == 0x46800000)
                    id.vehicleGlass = true;
                if (id.number && (!pixel || id.vehicleGlass)) break;
            }
            if (!id.number) id.number = 0x80000000u | size;
            known.emplace(shader,Entry{id,pixel});
            return id;
        }

    private:
        struct Entry { Identity id; bool pixel; };
        uint32_t current = 0;
        std::unordered_map<const void*,Entry> known;
        std::vector<uint32_t> code;
    };
}
