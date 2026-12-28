#pragma once
#include "upscaleinputflags.hlsli"

// Included after Device and FrameParams in the helper. Descriptor ranges are reused only
// after the direct queue's corresponding allocator has completed.
class UpscaleInputs
{
    struct Constants
    {
        UINT width, height, outputWidth, outputHeight, features, padding;
        float sampleOffset[2], previousOffset[2], previousScale[2];
        UINT previousWidth, previousHeight;
        RenderScene::LightingDepthProjection depth;
        UpscaleInput::MotionWindow motionWindow;
        RenderScene::CasterHint caster;
        float casterSunView[4];
    };
    static_assert(sizeof(Constants) == 44 * sizeof(UINT));
    static constexpr UINT SizeConstants = sizeof(Constants) / sizeof(UINT);
    static constexpr UINT SrvCount = 9, ProfileSlot = SrvCount + 5, Count = ProfileSlot + 1;
    UINT inputPages = 0; // the immutable fallback page follows the temporal ring
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> prepare, fallback, shadowMotion, storeShadowMotion;
    Constants shadowInputs{};
    bool reportedShadowMotion = false;

    // Sample one dispatch per 60 moving frames. Read it only on reuse of
    // the same fenced direct allocator, without waiting on the CPU here.
    struct ShadowProfile
    {
        static constexpr UINT Words = UpscaleInput::CasterBins * UpscaleInput::CasterStripes;
        static constexpr UINT Bytes = Words*sizeof(UINT);
        ComPtr<ID3D12Resource> counters, results;
        ComPtr<ID3D12DescriptorHeap> clearHeap;
        bool pending[Device::Frames]{};
        UINT sequence = 0;

        void Init(ID3D12Device* dev)
        {
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            desc.Width = Bytes;
            desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
            desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            D3D12_HEAP_PROPERTIES props{D3D12_HEAP_TYPE_DEFAULT,D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                D3D12_MEMORY_POOL_UNKNOWN,1,1};
            D3D12_DESCRIPTOR_HEAP_DESC hd{};
            hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            hd.NumDescriptors = 1;
            if (FAILED(dev->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&clearHeap))) ||
                FAILED(dev->CreateCommittedResource(&props,D3D12_HEAP_FLAG_NONE,&desc,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS,nullptr,IID_PPV_ARGS(&counters)))) return;
            desc.Width *= Device::Frames;
            desc.Flags = D3D12_RESOURCE_FLAG_NONE;
            props.Type = D3D12_HEAP_TYPE_READBACK;
            if (FAILED(dev->CreateCommittedResource(&props,D3D12_HEAP_FLAG_NONE,&desc,
                D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&results)))) return;
            D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
            view.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            view.Format = DXGI_FORMAT_R32_UINT;
            view.Buffer.NumElements = Words;
            dev->CreateUnorderedAccessView(counters.Get(),nullptr,&view,clearHeap->GetCPUDescriptorHandleForHeapStart());
        }

        bool Begin(ID3D12GraphicsCommandList* cmd, UINT page, D3D12_GPU_DESCRIPTOR_HANDLE gpu, bool eligible)
        {
            if (!results) return false;
            if (pending[page])
            {
                pending[page] = false;
                const D3D12_RANGE read{page*Bytes,(page+1)*Bytes};
                void* data = nullptr;
                if (SUCCEEDED(results->Map(0,&read,&data)))
                {
                    const auto* words = static_cast<const UINT*>(data) + page*Words;
                    UINT bins[UpscaleInput::CasterBins]{};
                    static_assert(UpscaleInput::CasterBins == 6);
                    for (UINT i=0; i<Words; ++i) bins[i/UpscaleInput::CasterStripes] += words[i];
                    const D3D12_RANGE none{};
                    results->Unmap(0,&none);
                    Log("FG caster pixels: rejected receiver %u, motion %u, depth/history %u, edge %u, corrected forward %u, reverse %u",
                        bins[0],bins[1],bins[2],bins[3],bins[4],bins[5]);
                }
            }
            if (!eligible || (sequence++ % 60u)) return false;
            const UINT zeros[4]{};
            cmd->ClearUnorderedAccessViewUint(gpu,clearHeap->GetCPUDescriptorHandleForHeapStart(),
                counters.Get(),zeros,0,nullptr);
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            barrier.UAV.pResource = counters.Get();
            cmd->ResourceBarrier(1,&barrier);
            return true;
        }

        void End(ID3D12GraphicsCommandList* cmd, UINT page)
        {
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition = {counters.Get(),0,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE};
            cmd->ResourceBarrier(1,&barrier);
            cmd->CopyBufferRegion(results.Get(),page*Bytes,counters.Get(),0,Bytes);
            std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);
            cmd->ResourceBarrier(1,&barrier);
            pending[page] = true;
        }
    } profile;
    ComPtr<ID3D12DescriptorHeap> heap;
    ComPtr<ID3D12Resource> motion, reactive, composition;
    ComPtr<ID3D12Resource> lighting[2];
    using InputHistory = RenderScene::DX12::InputHistory;
    InputHistory history;
    static constexpr UINT IdleLimit = 60;
    static_assert(IdleLimit >= Device::Frames);
    UINT unlitFrames = 0, directMotionFrames = 0;
    struct ScratchRetry
    {
        RenderScene::RetryBackoff backoff;
        bool disabled = false;
    };
    ScratchRetry motionRetry, maskRetry, lightingRetry;
    D3D12_RESOURCE_DESC scratchDesc{};
    UINT stride = 0;
    struct PageViews
    {
        static constexpr UINT Empty = 2, Retired = 3; // live lighting slots are 0 and 1
        UINT output = Empty;
        bool litScene = false;
        bool history = false;
        bool reflection = false;
        bool motion = false;
        bool masks = false;
    };
    PageViews pages[Device::Frames]{};

    void WriteView(ID3D12Device* dev, D3D12_CPU_DESCRIPTOR_HANDLE cpu, UINT i, ID3D12Resource* texture) const
    {
        static constexpr DXGI_FORMAT formats[] = { DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R16G16_FLOAT,
            DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_B8G8R8A8_UNORM,
            DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16G16_FLOAT,
            DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R16_FLOAT,
            DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R32_UINT };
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
            view.ViewDimension = i == ProfileSlot ? D3D12_UAV_DIMENSION_BUFFER : D3D12_UAV_DIMENSION_TEXTURE2D;
            if (i == ProfileSlot) view.Buffer.NumElements = ShadowProfile::Words;
            view.Format = formats[i];
            dev->CreateUnorderedAccessView(texture, nullptr, &view, cpu);
        }
    }

    // Once available, the enhanced masks live for the configuration.
    // The fallback shader only reads t0 and writes u3.
    void InitViews(Device& d)
    {
        using T = Protocol::Texture;
        auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
        ID3D12Resource* textures[] = {
            d.Texture(T::Color), d.Texture(T::Depth), d.Texture(T::Motion), d.Texture(T::Reactive),
            nullptr, nullptr, nullptr, nullptr, nullptr,
            motion.Get(), reactive.Get(), composition.Get(), d.Texture(T::Output), nullptr, profile.counters.Get()
        };
        static_assert(std::size(textures) == Count);
        for (UINT slot = 0; slot < inputPages; ++slot)
        {
            pages[slot].motion = motion != nullptr;
            pages[slot].masks = reactive != nullptr;
            for (UINT i = 0; i < Count; ++i) WriteView(d.device.Get(),cpu,i,textures[i]);
            cpu.ptr += SIZE_T(Count) * stride;
        }
        // A retry can use any allocator. Its immutable page must never
        // point into a retired DXR, lighting or motion allocation.
        if (fallback)
            for (UINT i = 0; i < Count; ++i)
                WriteView(d.device.Get(),cpu,i,(i == 0 || i == SrvCount + 3) ? textures[i] : nullptr);
    }

    static HRESULT CreateScratch(ID3D12Device* dev, const D3D12_RESOURCE_DESC& desc,
        ComPtr<ID3D12Resource>& target, D3D12_RESOURCE_STATES state)
    {
        D3D12_HEAP_PROPERTIES props{};
        props.Type = D3D12_HEAP_TYPE_DEFAULT;
        props.CreationNodeMask = props.VisibleNodeMask = 1;
        return dev->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc,
            state, nullptr, IID_PPV_ARGS(&target));
    }

    // Check the maximum render grid only on an allocation attempt.
    // A feature must fit as a unit. Standalone shadow tracking also
    // needs its own motion UAV at the same extent and format.
    bool EnsureScratch(Device& d, ScratchRetry& retry, const char* name, DXGI_FORMAT format,
        D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& first, ComPtr<ID3D12Resource>* second = nullptr,
        ComPtr<ID3D12Resource>* motionOutput = nullptr)
    {
        if (first) return true;
        if (retry.disabled) return false;
        const bool recovering = retry.backoff.Pending();
        if (recovering && !retry.backoff.Due(GetTickCount64())) return false;
        auto* dev = d.device.Get();
        auto desc = scratchDesc;
        desc.Format = format;
        const auto info = d.LocalVideoMemory();
        if (info.Budget)
        {
            const auto bytes = dev->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
            // Leave an invalid size report to CreateCommittedResource so
            // unsupported descriptions take the permanent failure path.
            const UINT count = 1u + (second != nullptr) + (motionOutput != nullptr);
            if (bytes != UINT64_MAX && !RenderScene::FitsLocalBudget(info.Budget, info.CurrentUsage, bytes, count))
            {
                if (!recovering)
                    Log("%s deferred, local usage %.1f MiB, budget %.1f MiB", name,
                        info.CurrentUsage / 1048576., info.Budget / 1048576.);
                retry.backoff.Failed(GetTickCount64());
                return false;
            }
        }
        HRESULT hr = CreateScratch(dev, desc, first, state);
        if (SUCCEEDED(hr) && second) hr = CreateScratch(dev, desc, *second, state);
        if (SUCCEEDED(hr) && motionOutput) hr = CreateScratch(dev, desc, *motionOutput, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if (FAILED(hr))
        {
            first.Reset();
            if (second) second->Reset();
            if (motionOutput) motionOutput->Reset();
            retry.disabled = hr != E_OUTOFMEMORY;
            if (retry.disabled) retry.backoff.Reset();
            else retry.backoff.Failed(GetTickCount64());
            if (!recovering || retry.disabled)
                Log("%s unavailable (0x%08X), %s", name, unsigned(hr),
                    retry.disabled ? "disabled until reconfiguration" : "will retry after memory pressure");
            return false;
        }
        if (recovering)
        {
            retry.backoff.Reset();
            Log("%s restored", name);
        }
        return true;
    }

    bool EnsureMotion(Device& d)
    {
        return EnsureScratch(d, motionRetry, "Enhanced motion", DXGI_FORMAT_R16G16_FLOAT,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, motion);
    }

    void RetireMotion()
    {
        for (auto& page : pages) page.motion = false;
        motion.Reset();
        directMotionFrames = 0;
    }

    void EnsureMasks(Device& d)
    {
        EnsureScratch(d, maskRetry, "Enhanced FSR masks", DXGI_FORMAT_R16_FLOAT,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, reactive, std::addressof(composition));
    }

    // FSR masks and moving sun shadows can share the same history. If a
    // shadow is the sole reason to allocate motion, reserve all three
    // textures together and keep host motion on any allocation failure.
    bool EnsureLighting(Device& d)
    {
        unlitFrames = 0;
        return EnsureScratch(d, lightingRetry, "Lighting history", DXGI_FORMAT_R16G16_FLOAT,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, lighting[0], std::addressof(lighting[1]),
            motion ? nullptr : std::addressof(motion));
    }

    void RetireLighting()
    {
        // Count at most once per evaluation. A full ring has waited
        // on every older allocator.
        // Generate never samples these textures. Mark unused pages stale
        // even if the next allocation reuses the same address and parity.
        if (!lighting[0] || ++unlitFrames < IdleLimit) return;
        for (auto& page : pages)
            if (page.output != PageViews::Empty) page.output = PageViews::Retired;
        if (!prepare) RetireMotion();
        lighting[0].Reset();
        lighting[1].Reset();
    }

public:
    bool Init(Device& d, UINT w, UINT h, bool enhance, bool masks, bool needSpatialFallback, bool generation)
    {
        const bool shadows = generation && d.CanWrite(DXGI_FORMAT_R16G16_FLOAT);
        if (!enhance && !needSpatialFallback && !shadows) return true;
        auto dev = d.device.Get();
        stride = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        inputPages = enhance || shadows ? Device::Frames : 0u;
        hd.NumDescriptors = (inputPages + (needSpatialFallback ? 1u : 0u)) * Count;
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
        if (needSpatialFallback && FAILED(dev->CreateComputePipelineState(&ps, IID_PPV_ARGS(&fallback)))) return false;
        scratchDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        scratchDesc.Width = w;
        scratchDesc.Height = h;
        scratchDesc.DepthOrArraySize = scratchDesc.MipLevels = 1;
        scratchDesc.SampleDesc.Count = 1;
        scratchDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        ps.CS = { PrepareInputsShader, sizeof(PrepareInputsShader) };
        if (enhance && (!d.CanWrite(DXGI_FORMAT_R16G16_FLOAT) ||
            FAILED(dev->CreateComputePipelineState(&ps, IID_PPV_ARGS(&prepare)))))
            Log("Enhanced motion unavailable, keeping game inputs");
        if (prepare)
        {
            // Interpolation reads the existing scratch in place. A missing
            // optional typed load must not disable input preparation.
            D3D12_FEATURE_DATA_FORMAT_SUPPORT support{ DXGI_FORMAT_R16G16_FLOAT };
            if (shadows && SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) &&
                (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD))
            {
                ps.CS = { ShadowMotionShader, sizeof(ShadowMotionShader) };
                if (FAILED(dev->CreateComputePipelineState(&ps, IID_PPV_ARGS(&shadowMotion))))
                    Log("Shared shadow motion unavailable");
            }
            // Motion-only FSR still uses the host's transparency mask.
            maskRetry.disabled = !masks || !d.CanWrite(DXGI_FORMAT_R16_FLOAT);
            if (masks && maskRetry.disabled) Log("Enhanced FSR masks unavailable, unsupported R16F UAV");
            // Without masks we may use the host vectors for the entire
            // session. Wait for the first pass that actually needs a UAV.
            if (!maskRetry.disabled && EnsureMotion(d)) EnsureMasks(d);
        }
        // A direct host input can also use this pipeline with enhancement
        // enabled. It writes motion without needing a typed UAV load.
        if (shadows && (!prepare || maskRetry.disabled))
        {
            ps.CS = { StoreShadowMotionShader, sizeof(StoreShadowMotionShader) };
            if (FAILED(dev->CreateComputePipelineState(&ps, IID_PPV_ARGS(&storeShadowMotion))))
                Log("Dedicated shadow motion unavailable");
        }
        if (shadowMotion || storeShadowMotion) profile.Init(dev);
        InitViews(d);
        return true;
    }

    bool PrepareInputs(Device& d)
    {
        shadowInputs = {};
        if (!prepare) return false;
        if (motion) return true;
        // DXR can export reflected motion before we know which outputs
        // Dispatch will need. Respect an existing allocation backoff here.
        if (maskRetry.disabled)
            return !motionRetry.disabled && (!motionRetry.backoff.Pending() || motionRetry.backoff.Due(GetTickCount64()));
        if (!EnsureMotion(d)) return false;
        // A recovered motion texture can be used immediately. Delay the
        // next allocation so the budget reflects that new texture.
        maskRetry.backoff.Failed(GetTickCount64());
        return true;
    }

    void DiscardHistory()
    {
        history = {};
        shadowInputs = {};
    }

    // The failed evaluation already accounted for scratch lifetime.
    // This replacement list only scales the game colour into the output.
    void ScaleFallback(ID3D12GraphicsCommandList* cmd, const FrameParams& frame)
    {
        const Constants sizes{frame.width,frame.height,frame.outputWidth,frame.outputHeight};
        Run(cmd, inputPages, fallback.Get(), sizes, frame.outputWidth, frame.outputHeight);
    }

    void Dispatch(Device& d, ID3D12GraphicsCommandList* cmd, FrameParams& frame, ID3D12Resource* reflected,
        const RenderScene::FrameData* view, bool generating = false)
    {
        using T = Protocol::Texture;
        const UINT page = d.direct.frame;
        const UINT base = page * Count;
        auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
        cpu.ptr += SIZE_T(base) * stride;
        auto* dev = d.device.Get();
        if (maskRetry.backoff.Pending())
        {
            EnsureMasks(d);
            // After mask recovery, give DXGI time to account for both
            // allocations before considering the larger history pair.
            if (reactive) lightingRetry.backoff.Failed(GetTickCount64());
        }
        const bool shadowOnly = !prepare;
        using namespace UpscaleInput;
        const UINT baseFeatures = (frame.reactive ? InputTransparency : 0u) |
            (reflected ? InputReflection : 0u) | (reactive ? OutputMasks : 0u) |
            (generating ? InputInterpolation : 0u);
        const bool directMotion = CanSkipInputDispatch(baseFeatures,frame.partialMotion);
        const auto pass = SelectShadowPass(shadowOnly || directMotion, shadowMotion != nullptr, storeShadowMotion != nullptr);
        // Give pending FSR mask allocations priority over optional lighting.
        const bool track = generating && pass != ShadowPass::None && frame.TracksShadow() &&
            (shadowOnly || reactive || maskRetry.disabled);
        const bool caster = track && frame.caster.hint.Active();
        const bool lit = (reactive || shadowOnly || track) && frame.litColor;
        // The dedicated shadow path acquires its motion and history as a
        // unit. Otherwise reserve motion before any optional lighting pair.
        if (!shadowOnly && !directMotion && !motion && !EnsureMotion(d))
        {
            DiscardHistory();
            return;
        }
        using Projection = RenderScene::LightingDepthProjection;
        auto depth = lit && view ?
            Projection::From(*view,frame.width,frame.height,Projection::DepthAxis::InverseViewDepth) : Projection{};
        if (caster && !lit && frame.cameraNear > 0.f && frame.cameraFar > frame.cameraNear)
        {
            depth.inverseFar = 1.f/frame.cameraFar;
            depth.inverseRange = 1.f/frame.cameraNear - depth.inverseFar;
            std::memcpy(depth.previous,frame.caster.previous,sizeof(depth.previous));
        }
        const bool store = depth.inverseRange > 0.f && EnsureLighting(d);
        if (!store)
        {
            RetireLighting();
            if (shadowOnly)
            {
                DiscardHistory();
                return;
            }
        }
        // The motion window also applies to DLSS and motion-only FSR.
        const auto prior = history.Previous(frame.frameId,frame.reset);
        // A raster-only pair has its own projection and no DXR validity bit.
        // Never compare two different sources across a lighting mode change.
        const bool paired = store && prior.lighting && prior.litScene == lit;
        const bool reuse = paired && lit && view && (view->Flags & RenderScene::ReflectionFlags::HistoryValid);
        const bool casterReuse = caster && store && prior.ReuseCaster(lit,reuse);
        const bool sunReuse = reuse && frame.sunShadow.CanReuse(prior.sun);
        const bool shadowReuse = sunReuse || casterReuse;
        const bool sampleHistory = (reactive && reuse) || shadowReuse;
        UINT lightingFeatures = LightingFeatures(lit, reactive && frame.reactive, store, sampleHistory);
        if (caster && store)
            lightingFeatures |= InputCaster | OutputLighting |
                (casterReuse ? InputLightingHistory | InputCasterHistory : 0u);
        if (sunReuse && track) lightingFeatures |= InputSunMotion;
        const bool bindLit = (lightingFeatures & InputLighting) != 0;
        const UINT features = lightingFeatures | baseFeatures;
        // Even a direct read of the host texture advances the raster grid
        // and breaks the lighting chain. No stale shadow pass may follow.
        history = {frame.frameId,frame.width,frame.height,frame.rasterOffsetX,frame.rasterOffsetY,
                   store,store && frame.sunShadow.present,store && caster,store && lit};
        if (directMotion && !lightingFeatures)
        {
            if (maskRetry.disabled && motion && ++directMotionFrames >= IdleLimit) RetireMotion();
            return;
        }
        directMotionFrames = 0;
        const UINT slot = UINT(frame.frameId & 1);
        auto* current = store ? lighting[slot].Get() : nullptr;
        auto* previous = sampleHistory ? lighting[slot ^ 1].Get() : nullptr;
        // DXR owns t4 and t5 and can recreate them between frames. The
        // local history pair and the host specular input have known lifetimes.
        auto& views = pages[page];
        // An allocation retry may succeed while other pages are in use.
        // Refresh null UAVs only after that page's fence retires.
        if (motion && !views.motion)
        {
            WriteView(dev,cpu,SrvCount,motion.Get());
            views.motion = true;
        }
        if (reactive && !views.masks)
        {
            WriteView(dev,cpu,SrvCount+1,reactive.Get());
            WriteView(dev,cpu,SrvCount+2,composition.Get());
            views.masks = true;
        }
        if (bindLit || views.litScene)
            WriteView(dev,cpu,4,bindLit ? frame.litColor : nullptr);
        views.litScene = bindLit;
        const UINT output = store ? slot : PageViews::Empty;
        if (views.output != output || views.history != sampleHistory)
        {
            WriteView(dev,cpu,7,previous);
            // Prepare writes u4. The later shared shadow pass reads the
            // same field through t8 after the normal end-of-pass transition.
            if (prepare && shadowMotion) WriteView(dev,cpu,8,current);
            WriteView(dev,cpu,SrvCount+4,current);
            views.output = output;
            views.history = sampleHistory;
        }
        if (reflected || views.reflection)
            WriteView(dev,cpu,5,reflected);
        if (views.reflection != (reflected != nullptr))
        {
            WriteView(dev,cpu,6,reflected ? d.Texture(T::RtSpecular) : nullptr);
            views.reflection = reflected != nullptr;
        }
        const float scaleX = InputHistory::Scale(prior.width,frame.width);
        const float scaleY = InputHistory::Scale(prior.height,frame.height);
        const Constants constants{frame.width,frame.height,frame.outputWidth,frame.outputHeight,features,0u,
            {0.5f - frame.rasterOffsetX,0.5f - frame.rasterOffsetY},
            {prior.offsetX,prior.offsetY},{scaleX,scaleY},prior.width,prior.height,depth,
            PreviousMotionWindow(frame.width,frame.height,scaleX,scaleY,prior.offsetX,prior.offsetY),frame.caster.hint,
            {frame.casterSunView[0],frame.casterSunView[1],frame.casterSunView[2],frame.casterSunView[3]}};
        if (pass == ShadowPass::Dedicated)
        {
            // Leave motion and the lighting field untouched until the SDK
            // has consumed the host vectors. No 3x3 preparation is needed.
            shadowInputs = constants;
            return;
        }
        if (shadowReuse && track)
            shadowInputs = constants;
        d.MarkInputRefinement(cmd);
        RenderScene::DX12::TransitionCompute(cmd, {{reflected,true}, {current,false}});
        Run(cmd, page, prepare.Get(), constants, frame.width, frame.height);
        frame.motion = motion.Get();
        frame.mask = reactive.Get();
        frame.composition = composition.Get();
        RenderScene::DX12::TransitionCompute(cmd, {
            {current,true}, {frame.motion,true}, {frame.mask,true}, {frame.composition,true}, {reflected,false}
        });
    }

    void SkipShadowMotion()
    {
        // Enhanced inputs still use the history for upscaling during a
        // generation gap. Only the dedicated path is idle in that case.
        if (prepare || !storeShadowMotion) return;
        DiscardHistory();
        RetireLighting();
    }

    // True for any recorded dispatch, including a history-only seed.
    bool RefineShadowMotion(Device& d, ID3D12GraphicsCommandList* cmd, FrameParams& frame,
        const RenderScene::FrameData* view, bool reset)
    {
        if (!prepare)
        {
            if (!storeShadowMotion) return false;
            if (!frame.caster.hint.Active() && (!frame.litColor || !view || !frame.sunShadow.moving))
            {
                SkipShadowMotion();
                return false;
            }
            if (reset) DiscardHistory();
            Dispatch(d, cmd, frame, nullptr, view, true);
        }
        if (!shadowInputs.width) return false;
        if (!frame.motion)
        {
            // An interpolation reset can arrive after the upscaler ran.
            // Still seed the field for the next pair, without correction.
            if (reset) shadowInputs.features &= ~UpscaleInput::InputLightingHistory;
            auto* current = lighting[frame.frameId & 1].Get();
            RenderScene::DX12::TransitionCompute(cmd, false, current);
            Run(cmd, d.direct.frame, storeShadowMotion.Get(), shadowInputs, frame.width, frame.height);
            if (UpscaleInput::WritesPreparedMotion(true,shadowInputs.features)) frame.motion = motion.Get();
            RenderScene::DX12::TransitionCompute(cmd, true, current, frame.motion);
            return true;
        }
        if (reset) return false;
        RenderScene::DX12::TransitionCompute(cmd, false, frame.motion);
        Run(cmd, d.direct.frame, shadowMotion.Get(), shadowInputs, frame.width, frame.height);
        RenderScene::DX12::TransitionCompute(cmd, true, frame.motion);
        return true;
    }

private:
    // The SDK switches heaps and root signatures between the two passes.
    void Run(ID3D12GraphicsCommandList* cmd, UINT page, ID3D12PipelineState* pipeline,
        const Constants& constants, UINT width, UINT height)
    {
        auto gpu = heap->GetGPUDescriptorHandleForHeapStart();
        gpu.ptr += UINT64(page) * Count * stride;
        ID3D12DescriptorHeap* heaps[] = { heap.Get() };
        cmd->SetDescriptorHeaps(1, heaps);
        cmd->SetComputeRootSignature(root.Get());
        auto settings = constants;
        bool sample = false;
        if (pipeline == shadowMotion.Get() || pipeline == storeShadowMotion.Get())
        {
            auto slot = gpu;
            slot.ptr += UINT64(ProfileSlot)*stride;
            sample = profile.Begin(cmd,page,slot,(settings.features & UpscaleInput::InputCasterHistory) &&
                (settings.features & UpscaleInput::InputLightingHistory));
            if (sample) settings.features |= UpscaleInput::ProfileCaster;
        }
        cmd->SetComputeRoot32BitConstants(0, SizeConstants, &settings, 0);
        cmd->SetComputeRootDescriptorTable(1, gpu);
        if (!reportedShadowMotion && (pipeline == shadowMotion.Get() || pipeline == storeShadowMotion.Get()) &&
            (constants.features & UpscaleInput::InputLightingHistory))
        {
            reportedShadowMotion = true;
            Log("Frame generation shadow motion recorded at %ux%u (%s lighting history)",
                width, height, pipeline == shadowMotion.Get() ? "shared" : "dedicated");
        }
        cmd->SetPipelineState(pipeline);
        cmd->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
        if (sample) profile.End(cmd,page);
    }
};
