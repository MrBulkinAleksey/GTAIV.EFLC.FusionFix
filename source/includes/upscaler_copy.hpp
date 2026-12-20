#pragma once

#include <d3d12.h>

namespace UpscalerProtocol
{
    // Both endpoints are single-sampled. The active top-left rectangle
    // may be smaller than either allocation under dynamic resolution.
    inline void CopyActiveRegion(ID3D12GraphicsCommandList* cmd, ID3D12Resource* destination,
        ID3D12Resource* source, UINT width, UINT height)
    {
        D3D12_TEXTURE_COPY_LOCATION to{};
        to.pResource = destination;
        to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION from{};
        from.pResource = source;
        from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        const D3D12_BOX box{0,0,0,width,height,1};
        cmd->CopyTextureRegion(&to,0,0,0,&from,&box);
    }
}
