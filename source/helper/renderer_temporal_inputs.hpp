#pragma once

#include <cstdint>
#include "renderer/display_transfer.hpp"

struct ID3D12Resource;

namespace RenderScene::DX12
{
    struct UpscaleInputs
    {
        ID3D12Resource* color = nullptr;
        ID3D12Resource* depth = nullptr;
        ID3D12Resource* motion = nullptr;
        ID3D12Resource* reactive = nullptr;
        ID3D12Resource* composition = nullptr;
        // Optional G-buffer guides for future Ray Reconstruction backends.
        ID3D12Resource* diffuseAlbedo = nullptr;
        ID3D12Resource* specularAlbedo = nullptr;
        ID3D12Resource* normalRoughness = nullptr;
        ID3D12Resource* specularHitDistance = nullptr;
        ID3D12Resource* output = nullptr;
        uint32_t renderWidth = 0;
        uint32_t renderHeight = 0;
        uint32_t displayWidth = 0;
        uint32_t displayHeight = 0;
        float jitterX = 0.0f;
        float jitterY = 0.0f;
        float motionScaleX = 1.0f;
        float motionScaleY = 1.0f;
        float sharpness = 0.0f;
        float frameTimeMs = 16.6667f;
        float cameraNear = 0.1f;
        float cameraFar = 1000.0f;
        float cameraFovY = 0.785398f;
        bool reset = false;

        bool CanUpscale(bool useMasks) const
        {
            return color && depth && motion && output && output != color && output != depth && output != motion &&
                (!useMasks || (output != reactive && output != composition));
        }
    };

    struct FrameGenInputs
    {
        ID3D12Resource* depth = nullptr;
        ID3D12Resource* motion = nullptr;
        ID3D12Resource* presentColor = nullptr;
        ID3D12Resource* hudLess = nullptr;
        ID3D12Resource* generatedOutput = nullptr;
        uint64_t frameId = 0;
        uint32_t renderWidth = 0;
        uint32_t renderHeight = 0;
        float jitterX = 0.0f;
        float jitterY = 0.0f;
        float motionScaleX = 1.0f;
        float motionScaleY = 1.0f;
        float frameTimeMs = 16.6667f;
        float cameraNear = 0.1f;
        float cameraFar = 1000.0f;
        float cameraFovY = 0.785398f;
        float cameraPosition[3]{};
        float cameraUp[3]{ 0.0f, 0.0f, 1.0f };
        float cameraRight[3]{ 1.0f, 0.0f, 0.0f };
        float cameraForward[3]{ 0.0f, 1.0f, 0.0f };
        float maxLuminance = DefaultGenerationPeakNits;
        bool reset = false;

        // The HUD-less resource is selected at Prepare, possibly with
        // a different input struct than the one supplied at Generate.
        bool CanGenerate(const ID3D12Resource* preparedHudLess) const
        {
            return presentColor && generatedOutput && generatedOutput != presentColor &&
                generatedOutput != preparedHudLess;
        }
    };
}
