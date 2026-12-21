module;

#include <common.hxx>
#include <algorithm>
#include <iterator>
#include <unordered_map>
#include <vector>

export module shaderidentity;

// The motion pass and draw captures share one render-thread shader cache.
// Keep lookup independent of RenderSkip, which calls into temporal itself.
export namespace DrawCapture
{
    // A shader's FusionShaders signature (a def of "FusionShaders" and its number), its size with the top bit for one without
    uint32_t ShaderNumber(IUnknown* shader, bool pixel);
    bool VehicleGlassShader(IDirect3DPixelShader9* shader);
}

namespace DrawCapture
{
    static std::vector<const void*> vehicleGlass;

    bool VehicleGlassShader(IDirect3DPixelShader9* shader)
    {
        return std::find(vehicleGlass.begin(), vehicleGlass.end(), shader) != vehicleGlass.end();
    }

    uint32_t ShaderNumber(IUnknown* shader, bool pixel)
    {
        static std::unordered_map<const void*, uint32_t> known;
        if (!shader)
            return 0;
        if (auto it = known.find(shader); it != known.end())
            return it->second;
        UINT size = 0;
        uint32_t number = 0;
        auto getFunction = [&](void* data, UINT* bytes)
        {
            return pixel ? static_cast<IDirect3DPixelShader9*>(shader)->GetFunction(data, bytes)
                         : static_cast<IDirect3DVertexShader9*>(shader)->GetFunction(data, bytes);
        };
        if (SUCCEEDED(getFunction(nullptr, &size)) && size >= 16)
        {
            std::vector<uint32_t> code(size / 4);
            if (SUCCEEDED(getFunction(code.data(), &size)))
            {
                // c199 in the three forward vehglass variants. Older shader
                // packages lack the replay marker and keep opaque-only SSR.
                static constexpr uint32_t glassDef[] = { 0x3f59999a, 0x3f200000, 0xbe800000, 0x46800000 };
                if (pixel && std::search(code.begin(), code.end(), std::begin(glassDef), std::end(glassDef)) != code.end())
                    vehicleGlass.push_back(shader);
                for (size_t i = 0; i + 3 < code.size(); ++i)
                    if (code[i] == 0x69737546 && code[i + 1] == 0x68536E6F && code[i + 2] == 0x72656461)
                    {
                        number = code[i + 3];
                        break;
                    }
            }
            if (!number)
                number = 0x80000000u | size;
        }
        known.emplace(shader, number);
        return number;
    }
}
