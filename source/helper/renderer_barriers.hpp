#pragma once

#include <d3d12.h>
#include <cstddef>

namespace RenderScene::DX12
{
    struct ComputeTransition
    {
        ID3D12Resource* texture;
        bool read;
    };

    // Inputs and outputs can change in opposite directions at a pass
    // boundary. Record all transitions together, omitting unused resources.
    template<std::size_t N>
    inline void TransitionCompute(ID3D12GraphicsCommandList* cmd, const ComputeTransition (&changes)[N])
    {
        D3D12_RESOURCE_BARRIER barriers[N]{};
        UINT count = 0;
        for (const auto& [texture,read] : changes)
        {
            if (!texture) continue;
            auto& barrier = barriers[count++];
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition.pResource = texture;
            barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            barrier.Transition.StateBefore = read ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            barrier.Transition.StateAfter = read ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        }
        if (count) cmd->ResourceBarrier(count, barriers);
    }

    template<class... Textures>
    inline void TransitionCompute(ID3D12GraphicsCommandList* cmd, bool read, Textures... textures)
    {
        const ComputeTransition changes[] = { ComputeTransition{textures,read}... };
        TransitionCompute(cmd, changes);
    }
}
