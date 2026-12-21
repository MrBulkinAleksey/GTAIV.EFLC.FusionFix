#pragma once
#include "upscaleinputflags.hlsli"

// Included after Device and FrameParams in the helper. Descriptor ranges are reused only
// after the direct queue's corresponding allocator has completed.
class UpscaleInputs
{
    static constexpr UINT SizeConstants = 14;
    static constexpr UINT SrvCount = 8, Count = SrvCount + 5;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> prepare, fallback;
    ComPtr<ID3D12DescriptorHeap> heap;
    ComPtr<ID3D12Resource> motion, reactive, composition;
    ComPtr<ID3D12Resource> lighting[2];
    uint64_t lastLitFrame = 0;
    UINT unlitFrames = 0;
    bool lightingFailed = false;
    UINT lastWidth = 0, lastHeight = 0;
    float lastJitterX = 0.f, lastJitterY = 0.f;
    UINT stride = 0;
    struct PageViews
    {
        static constexpr UINT Empty = 2, Retired = 3; // live lighting slots are 0 and 1
        UINT output = Empty;
        bool history = false;
        bool reflection = false;
    };
    PageViews pages[Device::Frames]{};

    void WriteView(ID3D12Device* dev, D3D12_CPU_DESCRIPTOR_HANDLE cpu, UINT i, ID3D12Resource* texture) const
    {
        static constexpr DXGI_FORMAT formats[] = { DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R16G16_FLOAT,
            DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_B8G8R8A8_UNORM,
            DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R16_FLOAT,
            DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16_FLOAT };
        static_assert(std::size(formats) == Count);
        cpu.ptr += SIZE_T(i) * stride;
        if (i < SrvCount)
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC view{};
            view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            view.Texture2D.MipLevels = 1;
            view.Format = formats[i];
            dev->CreateShaderResourceView(texture, &view, cpu);
        }
        else
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
            view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            view.Format = formats[i];
            dev->CreateUnorderedAccessView(texture, nullptr, &view, cpu);
        }
    }

    // Shared inputs and upscaler scratch textures live for the configuration.
    // The fallback shader only reads t0 and writes u3.
    void InitViews(Device& d)
    {
        using T = Protocol::Texture;
        auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
        ID3D12Resource* textures[] = {
            d.Texture(T::Color), d.Texture(T::Depth), d.Texture(T::Motion), d.Texture(T::Reactive),
            nullptr, nullptr, nullptr, nullptr,
            motion.Get(), reactive.Get(), composition.Get(), d.Texture(T::Output), nullptr
        };
        static_assert(std::size(textures) == Count);
        for (UINT slot = 0; slot < Device::Frames; ++slot)
        {
            for (UINT i = 0; i < Count; ++i) WriteView(d.device.Get(),cpu,i,textures[i]);
            cpu.ptr += SIZE_T(Count) * stride;
        }
    }

    static bool CreateScratch(ID3D12Device* dev, const D3D12_RESOURCE_DESC& desc,
        ComPtr<ID3D12Resource>& target, D3D12_RESOURCE_STATES state)
    {
        D3D12_HEAP_PROPERTIES props{};
        props.Type = D3D12_HEAP_TYPE_DEFAULT;
        props.CreationNodeMask = props.VisibleNodeMask = 1;
        return SUCCEEDED(dev->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc,
            state, nullptr, IID_PPV_ARGS(&target)));
    }

    // Only the FSR masks compare two lighting contributions. Reflection
    // motion alone needs neither history texture. Motion has the same
    // RG16F UAV format and maximum extent, including dynamic resolution.
    bool EnsureLighting(ID3D12Device* dev)
    {
        unlitFrames = 0;
        if (lighting[0]) return true;
        if (lightingFailed) return false;
        const auto desc = motion->GetDesc();
        for (auto& target : lighting)
        {
            if (!CreateScratch(dev, desc, target, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE))
            {
                lighting[0].Reset();
                lighting[1].Reset();
                lightingFailed = true;
                Log("Lighting history unavailable, keeping transparency and motion masks");
                return false;
            }
        }
        return true;
    }

    void RetireLighting()
    {
        // Each Dispatch follows its own direct BeginFrame, including a
        // spatial retry. A full ring has waited on every older allocator.
        // Generate never samples these textures. Mark unused pages stale
        // even if the next allocation reuses the same address and parity.
        constexpr UINT idleLimit = 60;
        static_assert(idleLimit >= Device::Frames);
        if (!lighting[0] || ++unlitFrames < idleLimit) return;
        for (auto& page : pages)
            if (page.output != PageViews::Empty) page.output = PageViews::Retired;
        lighting[0].Reset();
        lighting[1].Reset();
    }

public:
    bool Init(Device& d, UINT w, UINT h, bool enhance, bool masks, bool mayResize)
    {
        if (!enhance && !mayResize) return true;
        auto dev = d.device.Get();
        stride = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        hd.NumDescriptors = Device::Frames * Count;
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)))) return false;
        D3D12_DESCRIPTOR_RANGE ranges[2] = {
            { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, SrvCount, 0, 0, 0 },
            { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, Count - SrvCount, 0, 0, SrvCount }
        };
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants = { 0, 0, SizeConstants };
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = { 2, ranges };
        D3D12_ROOT_SIGNATURE_DESC rs{};
        rs.NumParameters = 2;
        rs.pParameters = params;
        ComPtr<ID3DBlob> blob;
        if (FAILED(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)) ||
            FAILED(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)))) return false;
        D3D12_COMPUTE_PIPELINE_STATE_DESC ps{};
        ps.pRootSignature = root.Get();
        ps.CS = { SpatialFallbackShader, sizeof(SpatialFallbackShader) };
        if (mayResize && FAILED(dev->CreateComputePipelineState(&ps, IID_PPV_ARGS(&fallback)))) return false;
        if (!enhance)
        {
            InitViews(d);
            return true;
        }
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = w;
        desc.Height = h;
        desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        auto create = [&](DXGI_FORMAT format, ComPtr<ID3D12Resource>& target)
        {
            desc.Format = format;
            return CreateScratch(dev, desc, target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        };
        ps.CS = { PrepareInputsShader, sizeof(PrepareInputsShader) };
        if (!d.CanWrite(DXGI_FORMAT_R16G16_FLOAT) || !create(DXGI_FORMAT_R16G16_FLOAT, motion) ||
            FAILED(dev->CreateComputePipelineState(&ps, IID_PPV_ARGS(&prepare))))
        {
            motion.Reset();
            Log("Enhanced motion unavailable, keeping game inputs");
        }
        else if (masks && (!d.CanWrite(DXGI_FORMAT_R16_FLOAT) ||
            !create(DXGI_FORMAT_R16_FLOAT, reactive) || !create(DXGI_FORMAT_R16_FLOAT, composition)))
        {
            // The motion-only shader path also works for FSR. ForUpscale
            // will use the host's transparency mask when one was supplied.
            reactive.Reset();
            composition.Reset();
            Log("Enhanced FSR masks unavailable, keeping refined motion and game transparency");
        }
        InitViews(d);
        return true;
    }

    bool Available() const { return prepare != nullptr; }
    void DiscardHistory() { lastLitFrame = 0; }

    void Dispatch(Device& d, ID3D12GraphicsCommandList* cmd, FrameParams& frame, ID3D12Resource* reflected, bool spatial)
    {
        using T = Protocol::Texture;
        const UINT page = d.direct.frame;
        const UINT base = page * Count;
        auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
        cpu.ptr += SIZE_T(base) * stride;
        auto gpu = heap->GetGPUDescriptorHandleForHeapStart();
        gpu.ptr += UINT64(base) * stride;
        auto* dev = d.device.Get();
        const bool lit = !spatial && reactive && frame.litColor && EnsureLighting(dev);
        if (!lit) RetireLighting();
        const bool reuse = lit && !frame.reset && lastLitFrame && RenderScene::ConsecutiveFrames(lastLitFrame, frame.frameId);
        const UINT slot = UINT(frame.frameId & 1);
        auto* current = lit ? lighting[slot].Get() : nullptr;
        auto* previous = reuse ? lighting[slot ^ 1].Get() : nullptr;
        // DXR owns t4 and t5 and can recreate them between frames. The
        // local history pair and the host specular input have known lifetimes.
        auto& views = pages[page];
        if (lit || views.output != PageViews::Empty)
            WriteView(dev,cpu,4,lit ? frame.litColor : nullptr);
        const UINT output = lit ? slot : PageViews::Empty;
        if (views.output != output || views.history != reuse)
        {
            WriteView(dev,cpu,7,previous);
            WriteView(dev,cpu,SrvCount+4,current);
            views.output = output;
            views.history = reuse;
        }
        if (reflected || views.reflection)
            WriteView(dev,cpu,5,reflected);
        if (views.reflection != (reflected != nullptr))
        {
            WriteView(dev,cpu,6,reflected ? d.Texture(T::RtSpecular) : nullptr);
            views.reflection = reflected != nullptr;
        }
        ID3D12DescriptorHeap* heaps[] = { heap.Get() };
        cmd->SetDescriptorHeaps(1, heaps);
        cmd->SetComputeRootSignature(root.Get());
        using namespace UpscaleInput;
        const UINT features = (frame.reactive ? InputTransparency : 0u) | (lit ? InputLighting : 0u) |
            (reflected ? InputReflection : 0u) | (reactive ? OutputMasks : 0u) | (reuse ? InputLightingHistory : 0u);
        const float scaleX = reuse && lastWidth != frame.width ? float(lastWidth) / frame.width : 1.f;
        const float scaleY = reuse && lastHeight != frame.height ? float(lastHeight) / frame.height : 1.f;
        const UINT constants[] = { frame.width,frame.height,frame.outputWidth,frame.outputHeight,features,0u,
            std::bit_cast<UINT>(0.5f - frame.jitterX), std::bit_cast<UINT>(0.5f - frame.jitterY),
            std::bit_cast<UINT>(lastJitterX), std::bit_cast<UINT>(lastJitterY),
            std::bit_cast<UINT>(scaleX), std::bit_cast<UINT>(scaleY), lastWidth, lastHeight };
        static_assert(std::size(constants) == SizeConstants);
        cmd->SetComputeRoot32BitConstants(0, std::size(constants), constants, 0);
        if (current) RenderScene::DX12::TransitionCompute(cmd, false, current);
        cmd->SetComputeRootDescriptorTable(1, gpu);
        cmd->SetPipelineState(spatial ? fallback.Get() : prepare.Get());
        cmd->Dispatch(((spatial ? frame.outputWidth : frame.width) + 7) / 8,
            ((spatial ? frame.outputHeight : frame.height) + 7) / 8, 1);
        // The fallback replaces a discarded recording. Never reuse that frame.
        lastLitFrame = lit ? frame.frameId : 0;
        if (current)
        {
            lastWidth = frame.width;
            lastHeight = frame.height;
            lastJitterX = frame.jitterX;
            lastJitterY = frame.jitterY;
        }
        if (!spatial)
        {
            frame.motion = motion.Get();
            frame.mask = reactive.Get();
            frame.composition = composition.Get();
            RenderScene::DX12::TransitionCompute(cmd, true, current, frame.motion, frame.mask, frame.composition);
        }
    }
};
