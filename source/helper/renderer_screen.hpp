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
        // Direct point and spot falloff in the host's squared range term.
        // Fills retain their separate diffuse lobes.
        bool quarticLights{};

        bool Reads(const ID3D12Resource* resource) const
        {
            return resource && (resource == color || resource == depth || resource == normal ||
                resource == specular || resource == ssr || resource == glassColor || resource == diffuse ||
                resource == material || resource == water || resource == environment ||
                resource == motion || resource == reactive);
        }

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
        // The host can composite additive RGB over its own sky on a
        // negative-depth reflection miss. Other hosts receive a full hit.
        bool additiveSky = false;

        bool Valid(bool traceReflections) const
        {
            if (!width || !height || (glass && glass == hdr)) return false;
            return !traceReflections || (reflection && reflection != hdr && reflection != glass);
        }

        bool Compatible(const ScreenInputs& inputs, bool traceReflections) const
        {
            return inputs.Valid() && Valid(traceReflections) && !inputs.Reads(hdr) &&
                !inputs.Reads(glass) && (!traceReflections || !inputs.Reads(reflection));
        }

        bool Fits(uint64_t availableWidth, uint32_t availableHeight, bool halfSize = false) const
        {
            // TraceGlass rounds down and reserves at least the frame stamp.
            if (halfSize) return availableWidth && availableHeight &&
                width / 2 <= availableWidth && height / 2 <= availableHeight;
            return width <= availableWidth && height <= availableHeight;
        }
    };
}
