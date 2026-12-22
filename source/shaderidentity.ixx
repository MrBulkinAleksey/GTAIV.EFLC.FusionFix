module;

#include <common.hxx>
#include <atomic>
#include <shader_identity.hpp>

export module shaderidentity;

// The motion pass and draw captures share one render-thread shader cache.
// Keep lookup independent of RenderSkip, which calls into temporal itself.
export namespace DrawCapture
{
    // A shader's FusionShaders signature (a def of "FusionShaders" and its number), its size with the top bit for one without
    uint32_t ShaderNumber(IUnknown* shader, bool pixel, bool* vehicleGlass = nullptr);
    void InvalidateShaderIdentities();
}

namespace DrawCapture
{
    static std::atomic<uint32_t> generation{0};

    void InvalidateShaderIdentities()
    {
        generation.fetch_add(1,std::memory_order_relaxed);
    }

    uint32_t ShaderNumber(IUnknown* shader, bool pixel, bool* vehicleGlass)
    {
        static GtaIV::ShaderIdentityCache cache;
        auto getFunction = [&](void* data, UINT* bytes)
        {
            return SUCCEEDED(pixel ? static_cast<IDirect3DPixelShader9*>(shader)->GetFunction(data, bytes)
                                   : static_cast<IDirect3DVertexShader9*>(shader)->GetFunction(data, bytes));
        };
        const auto id = cache.Lookup(shader,pixel,generation.load(std::memory_order_relaxed),getFunction);
        if (vehicleGlass) *vehicleGlass = id.vehicleGlass;
        return id.number;
    }
}
