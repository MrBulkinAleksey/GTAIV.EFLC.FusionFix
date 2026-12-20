#pragma once

#include <d3d12.h>
#include <initializer_list>

namespace RenderScene::DX12
{
    // Batch transitions at a compute pass boundary. Optional outputs may be null.
    template<class... Textures>
    inline void TransitionCompute(ID3D12GraphicsCommandList* cmd, bool read, Textures... textures)
    {
        D3D12_RESOURCE_BARRIER barriers[sizeof...(textures)]{};
        UINT count = 0;
        for (auto* texture : { textures... })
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
}
