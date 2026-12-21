#pragma once

#include <array>
#include <cstdint>

struct ID3D12Resource;

namespace RenderScene::DX12
{
    // Read-only host guides for the current frame.
    struct ScreenInputs
    {
        ID3D12Resource *color{}, *depth{}, *normal{}, *specular{}, *ssr{};
        ID3D12Resource *glassColor{}, *diffuse{}, *material{}, *water{};
        ID3D12Resource *environment{}, *motion{}, *reactive{};
        const float* environmentView{};
        // Optional vertical finish on untagged surfaces. Minimum gloss,
        // specular mask start, reciprocal mask width and peak gloss.
        std::array<float,4> verticalFinish{};
        // Camera-only or incomplete motion still supports filtering.
        // It cannot establish that the receiver is stationary.
        bool partialMotion{};

        bool Valid() const
        {
            return color && depth && normal && specular && (!environment || environmentView);
        }
    };

    struct Targets
    {
        uint32_t width{}, height{};
        ID3D12Resource *hdr{}, *reflection{};
        // RGB is prelit linear radiance weighted by sheet reflectance.
        // Add after local lighting. Alpha carries the pane depth.
        ID3D12Resource *glass{};
        bool exportReflectionMotion = true;
        // Set only when glass still contains the last rendered result.
        // A rotating or cleared target needs a full refresh.
        bool glassHistoryAvailable = false;

        bool Valid(bool traceReflections) const
        {
            if (!width || !height) return false;
            if (!traceReflections && !glass) return true;
            // Each active output is a separate UAV. The HDR target can
            // only double as an unused placeholder on lighting-only frames.
            return reflection && reflection != hdr && (!glass || (glass != reflection && glass != hdr));
        }
    };
}
