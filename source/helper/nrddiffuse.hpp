#pragma once

#include <d3d12.h>
#include <wrl/client.h>
#include <array>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>
#include "nrd/NRD.h"
#include "nrdcamera.hpp"

namespace RenderScene::DX12
{
    // One instance per renderer. All fallible setup (including PSO creation)
    // happens before ShadeLighting decides whether to split the diffuse term.
    template<UINT FrameSlots>
    class NrdDiffuse
    {
        using Log = void (*)(const char*, ...);
        template<class T> using Ptr = Microsoft::WRL::ComPtr<T>;
        using Type = nrd::ResourceType;
        static constexpr nrd::Identifier Id = 1;
        static constexpr nrd::Identifier ShadowId = 2;
        static constexpr std::array Types{ Type::IN_VIEWZ, Type::IN_NORMAL_ROUGHNESS, Type::IN_MV,
            Type::IN_DIFF_RADIANCE_HITDIST, Type::OUT_DIFF_RADIANCE_HITDIST,
            Type::IN_PENUMBRA, Type::OUT_SHADOW_TRANSLUCENCY };
        static constexpr std::array Formats{ DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R10G10B10A2_UNORM,
            DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT,
            DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R16_FLOAT };

        static void Require(bool ok, const char* message)
        {
            if (!ok) throw std::runtime_error(message);
        }

        static DXGI_FORMAT Format(nrd::Format format)
        {
            using F = nrd::Format;
            switch (format)
            {
            case F::R8_UNORM: return DXGI_FORMAT_R8_UNORM;
            case F::R8_SNORM: return DXGI_FORMAT_R8_SNORM;
            case F::R8_UINT: return DXGI_FORMAT_R8_UINT;
            case F::R8_SINT: return DXGI_FORMAT_R8_SINT;
            case F::RG8_UNORM: return DXGI_FORMAT_R8G8_UNORM;
            case F::RG8_SNORM: return DXGI_FORMAT_R8G8_SNORM;
            case F::RG8_UINT: return DXGI_FORMAT_R8G8_UINT;
            case F::RG8_SINT: return DXGI_FORMAT_R8G8_SINT;
            case F::RGBA8_UNORM: return DXGI_FORMAT_R8G8B8A8_UNORM;
            case F::RGBA8_SNORM: return DXGI_FORMAT_R8G8B8A8_SNORM;
            case F::RGBA8_UINT: return DXGI_FORMAT_R8G8B8A8_UINT;
            case F::RGBA8_SINT: return DXGI_FORMAT_R8G8B8A8_SINT;
            case F::RGBA8_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
            case F::R16_UNORM: return DXGI_FORMAT_R16_UNORM;
            case F::R16_SNORM: return DXGI_FORMAT_R16_SNORM;
            case F::R16_UINT: return DXGI_FORMAT_R16_UINT;
            case F::R16_SINT: return DXGI_FORMAT_R16_SINT;
            case F::R16_SFLOAT: return DXGI_FORMAT_R16_FLOAT;
            case F::RG16_UNORM: return DXGI_FORMAT_R16G16_UNORM;
            case F::RG16_SNORM: return DXGI_FORMAT_R16G16_SNORM;
            case F::RG16_UINT: return DXGI_FORMAT_R16G16_UINT;
            case F::RG16_SINT: return DXGI_FORMAT_R16G16_SINT;
            case F::RG16_SFLOAT: return DXGI_FORMAT_R16G16_FLOAT;
            case F::RGBA16_UNORM: return DXGI_FORMAT_R16G16B16A16_UNORM;
            case F::RGBA16_SNORM: return DXGI_FORMAT_R16G16B16A16_SNORM;
            case F::RGBA16_UINT: return DXGI_FORMAT_R16G16B16A16_UINT;
            case F::RGBA16_SINT: return DXGI_FORMAT_R16G16B16A16_SINT;
            case F::RGBA16_SFLOAT: return DXGI_FORMAT_R16G16B16A16_FLOAT;
            case F::R32_UINT: return DXGI_FORMAT_R32_UINT;
            case F::R32_SINT: return DXGI_FORMAT_R32_SINT;
            case F::R32_SFLOAT: return DXGI_FORMAT_R32_FLOAT;
            case F::RG32_UINT: return DXGI_FORMAT_R32G32_UINT;
            case F::RG32_SINT: return DXGI_FORMAT_R32G32_SINT;
            case F::RG32_SFLOAT: return DXGI_FORMAT_R32G32_FLOAT;
            case F::RGB32_UINT: return DXGI_FORMAT_R32G32B32_UINT;
            case F::RGB32_SINT: return DXGI_FORMAT_R32G32B32_SINT;
            case F::RGB32_SFLOAT: return DXGI_FORMAT_R32G32B32_FLOAT;
            case F::RGBA32_UINT: return DXGI_FORMAT_R32G32B32A32_UINT;
            case F::RGBA32_SINT: return DXGI_FORMAT_R32G32B32A32_SINT;
            case F::RGBA32_SFLOAT: return DXGI_FORMAT_R32G32B32A32_FLOAT;
            case F::R10_G10_B10_A2_UNORM: return DXGI_FORMAT_R10G10B10A2_UNORM;
            case F::R10_G10_B10_A2_UINT: return DXGI_FORMAT_R10G10B10A2_UINT;
            case F::R11_G11_B10_UFLOAT: return DXGI_FORMAT_R11G11B10_FLOAT;
            case F::R9_G9_B9_E5_UFLOAT: return DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
            default: throw std::runtime_error("unsupported NRD pool format " + std::to_string(uint32_t(format)));
            }
        }

        struct Runtime
        {
            HMODULE module = nullptr;
            nrd::Instance* instance = nullptr;
            decltype(&nrd::DestroyInstance) destroy = nullptr;
            decltype(&nrd::SetCommonSettings) settings = nullptr;
            decltype(&nrd::SetDenoiserSettings) denoiserSettings = nullptr;
            decltype(&nrd::GetComputeDispatches) dispatches = nullptr;
            const nrd::InstanceDesc* desc = nullptr;
            Ptr<ID3D12RootSignature> root;
            Ptr<ID3D12DescriptorHeap> heap;
            Ptr<ID3D12Resource> constants;
            uint8_t* mapped = nullptr;
            UINT step = 0, stride = 0, bindings = 0, srvCount = 0;
            uint16_t width = 0, height = 0;
            struct Texture
            {
                Ptr<ID3D12Resource> resource;
                D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                bool written = false;
            };
            std::vector<Texture> textures;
            std::vector<D3D12_RESOURCE_BARRIER> barriers;
            std::vector<Ptr<ID3D12PipelineState>> pipelines;
            const nrd::DispatchDesc* jobs = nullptr;
            uint32_t count = 0;
            bool lastCheckerboard = false;
            bool lastSun = false;
            NrdCamera previous{};

            ~Runtime()
            {
                if (mapped) constants->Unmap(0,nullptr);
                if (instance) destroy(*instance);
                if (module) FreeLibrary(module);
            }

            template<class T>
            T Symbol(const char* name)
            {
                auto p = GetProcAddress(module,name);
                Require(p != nullptr,name);
                return reinterpret_cast<T>(p);
            }

            void Load()
            {
                module = LoadLibraryExW(L"FusionFix.NRD.dll",nullptr,
                    LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
                Require(module != nullptr,"cannot load FusionFix.NRD.dll");
                const auto* lib = Symbol<decltype(&nrd::GetLibraryDesc)>("GetLibraryDesc")();
                Require(lib && lib->versionMajor == NRD_VERSION_MAJOR && lib->versionMinor == NRD_VERSION_MINOR &&
                    lib->versionBuild == NRD_VERSION_BUILD && lib->normalEncoding == nrd::NormalEncoding::R10_G10_B10_A2_UNORM &&
                    lib->roughnessEncoding == nrd::RoughnessEncoding::LINEAR,"incompatible NRD runtime");
                destroy = Symbol<decltype(destroy)>("DestroyInstance");
                settings = Symbol<decltype(settings)>("SetCommonSettings");
                denoiserSettings = Symbol<decltype(denoiserSettings)>("SetDenoiserSettings");
                dispatches = Symbol<decltype(dispatches)>("GetComputeDispatches");
                const nrd::DenoiserDesc denoisers[] = {
                    {Id,nrd::Denoiser::REBLUR_DIFFUSE},
                    {ShadowId,nrd::Denoiser::SIGMA_SHADOW},
                };
                const nrd::InstanceCreationDesc create{{},denoisers,2};
                Require(Symbol<decltype(&nrd::CreateInstance)>("CreateInstance")(create,instance) == nrd::Result::SUCCESS,
                    "cannot create REBLUR_DIFFUSE + SIGMA_SHADOW");
                desc = Symbol<decltype(&nrd::GetInstanceDesc)>("GetInstanceDesc")(*instance);
            }

            void Layout(ID3D12Device* device)
            {
                const auto& d = *desc;
                const auto& pool = d.descriptorPoolDesc;
                srvCount = pool.perSetTexturesMaxNum;
                bindings = srvCount + pool.perSetStorageTexturesMaxNum;
                stride = (d.constantBufferMaxDataSize + 255u) & ~255u;
                step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                D3D12_DESCRIPTOR_RANGE ranges[] = {
                    {D3D12_DESCRIPTOR_RANGE_TYPE_SRV,srvCount,d.resourcesBaseRegisterIndex,d.resourcesSpaceIndex,0},
                    {D3D12_DESCRIPTOR_RANGE_TYPE_UAV,pool.perSetStorageTexturesMaxNum,d.resourcesBaseRegisterIndex,d.resourcesSpaceIndex,srvCount}
                };
                D3D12_ROOT_PARAMETER params[2]{};
                params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
                params[0].Descriptor = {d.constantBufferRegisterIndex,d.constantBufferAndSamplersSpaceIndex};
                params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                params[1].DescriptorTable = {2,ranges};
                D3D12_STATIC_SAMPLER_DESC samplers[2]{};
                Require(d.samplersNum == 2,"unsupported NRD samplers");
                for (UINT i = 0; i < 2; ++i)
                {
                    auto& s = samplers[i];
                    s.Filter = d.samplers[i] == nrd::Sampler::LINEAR_CLAMP ?
                        D3D12_FILTER_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_MAG_MIP_POINT;
                    s.AddressU = s.AddressV = s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
                    s.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
                    s.MaxAnisotropy = 1;
                    s.MaxLOD = D3D12_FLOAT32_MAX;
                    s.ShaderRegister = d.samplersBaseRegisterIndex + i;
                    s.RegisterSpace = d.constantBufferAndSamplersSpaceIndex;
                }
                D3D12_ROOT_SIGNATURE_DESC layout{2,params,2,samplers,D3D12_ROOT_SIGNATURE_FLAG_NONE};
                Ptr<ID3DBlob> blob;
                Require(SUCCEEDED(D3D12SerializeRootSignature(&layout,D3D_ROOT_SIGNATURE_VERSION_1,&blob,nullptr)) &&
                    SUCCEEDED(device->CreateRootSignature(0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(&root))),
                    "cannot create NRD root signature");
                const UINT pages = pool.setsMaxNum * FrameSlots;
                D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,pages * bindings,
                    D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
                Require(SUCCEEDED(device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&heap))),"NRD descriptor allocation failed");
                D3D12_HEAP_PROPERTIES upload{D3D12_HEAP_TYPE_UPLOAD};
                D3D12_RESOURCE_DESC buffer{};
                buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                buffer.Width = UINT64(pages) * stride;
                buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = buffer.SampleDesc.Count = 1;
                buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                D3D12_RANGE noRead{};
                Require(SUCCEEDED(device->CreateCommittedResource(&upload,D3D12_HEAP_FLAG_NONE,&buffer,
                    D3D12_RESOURCE_STATE_GENERIC_READ,nullptr,IID_PPV_ARGS(&constants))) &&
                    SUCCEEDED(constants->Map(0,&noRead,reinterpret_cast<void**>(&mapped))),"NRD upload allocation failed");
                pipelines.resize(d.pipelinesNum);
            }

            template<class Create>
            void Init(ID3D12Device* device, UINT w, UINT h, Create create, Log log)
            {
                D3D12_FEATURE_DATA_FORMAT_SUPPORT support{DXGI_FORMAT_R10G10B10A2_UNORM};
                Require(SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT,&support,sizeof(support))) &&
                    (support.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) &&
                    (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE),"NRD normal UAV unsupported");
                Load();
                Layout(device);
                width = uint16_t((w + 1) / 2);
                height = uint16_t((h + 1) / 2);
                UINT64 bytes = 0;
                auto add = [&](DXGI_FORMAT format, UINT scale)
                {
                    textures.push_back({create((width + scale - 1) / scale,(height + scale - 1) / scale,format)});
                    const auto info = textures.back().resource->GetDesc();
                    bytes += device->GetResourceAllocationInfo(0,1,&info).SizeInBytes;
                };
                for (auto format : Formats) add(format,1);
                for (UINT i = 0; i < desc->permanentPoolSize; ++i)
                    add(Format(desc->permanentPool[i].format),desc->permanentPool[i].downsampleFactor);
                for (UINT i = 0; i < desc->transientPoolSize; ++i)
                    add(Format(desc->transientPool[i].format),desc->transientPool[i].downsampleFactor);
                barriers.resize(textures.size()+2);
                log("DXR NRD REBLUR_DIFFUSE + SIGMA_SHADOW %ux%u: %.2f MiB textures",unsigned(width),unsigned(height),double(bytes)/1048576.0);
            }

            Texture* Resource(const nrd::ResourceDesc& r)
            {
                size_t index = Types.size() + r.indexInPool;
                if (r.type == Type::TRANSIENT_POOL) index += desc->permanentPoolSize;
                else if (r.type != Type::PERMANENT_POOL)
                {
                    for (size_t i = 0; i < Types.size(); ++i)
                        if (r.type == Types[i]) return &textures[i];
                    return nullptr;
                }
                return index < textures.size() ? &textures[index] : nullptr;
            }

            void Prepare(ID3D12Device* device, UINT slot, const FrameData& frame, UINT w, UINT h, bool reset,
                bool checkerboard, bool denoiseSun)
            {
                NrdCamera camera;
                Require(camera.Read(frame,w,h),"invalid camera");
                if (checkerboard != lastCheckerboard || denoiseSun != lastSun) reset = true;
                if (reset) previous = camera;
                nrd::CommonSettings common{};
                common.frameIndex = frame.FrameIndex;
                common.denoisingRange = 1000.f;
                if (reset) common.accumulationMode = nrd::AccumulationMode::CLEAR_AND_RESTART;
                std::memcpy(common.worldToViewMatrix,camera.view,sizeof(camera.view));
                std::memcpy(common.viewToClipMatrix,camera.projection,sizeof(camera.projection));
                std::memcpy(common.worldToViewMatrixPrev,previous.view,sizeof(previous.view));
                std::memcpy(common.viewToClipMatrixPrev,previous.projection,sizeof(previous.projection));
                for (int i = 0; i < 2; ++i)
                {
                    common.resourceSize[i] = common.resourceSizePrev[i] = i ? height : width;
                    common.rectSize[i] = common.rectSizePrev[i] = uint16_t(((i ? h : w) + 1) / 2);
                    common.motionVectorScale[i] = camera.uvScale[i];
                    common.motionVectorBias[i] = previous.uvBias[i] - camera.uvBias[i];
                    common.cameraJitter[i] = camera.jitter[i];
                    common.cameraJitterPrev[i] = previous.jitter[i];
                }
                nrd::ReblurSettings reblur{};
                reblur.checkerboardMode = checkerboard ? nrd::CheckerboardMode::BLACK : nrd::CheckerboardMode::OFF;
                const nrd::Identifier ids[2] = {Id, ShadowId};
                const uint32_t idCount = denoiseSun ? 2u : 1u;
                Require(settings(*instance,common) == nrd::Result::SUCCESS &&
                    denoiserSettings(*instance,Id,&reblur) == nrd::Result::SUCCESS,"invalid REBLUR settings");
                if (denoiseSun)
                {
                    nrd::SigmaSettings sigma{};
                    sigma.lightDirection[0] = frame.SunDirection[0];
                    sigma.lightDirection[1] = frame.SunDirection[1];
                    sigma.lightDirection[2] = frame.SunDirection[2];
                    Require(denoiserSettings(*instance,ShadowId,&sigma) == nrd::Result::SUCCESS,
                        "invalid SIGMA settings");
                }
                Require(dispatches(*instance,ids,idCount,jobs,count) == nrd::Result::SUCCESS && count &&
                    count <= desc->descriptorPoolDesc.setsMaxNum,"invalid NRD dispatch plan");
                lastCheckerboard = checkerboard;
                lastSun = denoiseSun;
                previous = camera;
                for (UINT i = 0; i < count; ++i)
                {
                    const auto& job = jobs[i];
                    auto& pso = pipelines.at(job.pipelineIndex);
                    if (!pso)
                    {
                        const auto& dxil = desc->pipelines[job.pipelineIndex].computeShaderDXIL;
                        D3D12_COMPUTE_PIPELINE_STATE_DESC cs{};
                        cs.pRootSignature = root.Get();
                        cs.CS = {dxil.bytecode,SIZE_T(dxil.size)};
                        Require(dxil.bytecode && SUCCEEDED(device->CreateComputePipelineState(&cs,IID_PPV_ARGS(&pso))),
                            "cannot create NRD compute pipeline");
                    }
                    const UINT page = slot * desc->descriptorPoolDesc.setsMaxNum + i;
                    Require(job.constantBufferDataSize <= stride,"NRD constants overflow");
                    if (job.constantBufferDataSize)
                        std::memcpy(mapped + page * stride,job.constantBufferData,job.constantBufferDataSize);
                    UINT nextSrv = 0, nextUav = srvCount;
                    for (UINT j = 0; j < job.resourcesNum; ++j)
                    {
                        const auto& r = job.resources[j];
                        auto* texture = Resource(r);
                        const bool write = r.descriptorType == nrd::DescriptorType::STORAGE_TEXTURE;
                        const UINT offset = write ? nextUav++ : nextSrv++;
                        Require(texture && offset < (write ? bindings : srvCount),"invalid NRD binding");
                        auto handle = heap->GetCPUDescriptorHandleForHeapStart();
                        handle.ptr += SIZE_T(page * bindings + offset) * step;
                        if (write) device->CreateUnorderedAccessView(texture->resource.Get(),nullptr,nullptr,handle);
                        else device->CreateShaderResourceView(texture->resource.Get(),nullptr,handle);
                    }
                }
            }

            // Always start and end in UAV state, including the private pools.
            // A discarded command list then needs only a history reset.
            void Record(ID3D12GraphicsCommandList* cmd, UINT slot)
            {
                ID3D12DescriptorHeap* heaps[] = {heap.Get()};
                cmd->SetDescriptorHeaps(1,heaps);
                cmd->SetComputeRootSignature(root.Get());
                for (UINT i = 0; i < count; ++i)
                {
                    const auto& job = jobs[i];
                    const UINT page = slot * desc->descriptorPoolDesc.setsMaxNum + i;
                    auto table = heap->GetGPUDescriptorHandleForHeapStart();
                    table.ptr += UINT64(page * bindings) * step;
                    cmd->SetPipelineState(pipelines[job.pipelineIndex].Get());
                    cmd->SetComputeRootDescriptorTable(1,table);
                    cmd->SetComputeRootConstantBufferView(0,constants->GetGPUVirtualAddress() + UINT64(page) * stride);

                    // Keep the guides in SRV state across passes. Inputs can
                    // alias (unused confidence slots also point at IN_VIEWZ).
                    UINT n = 0;
                    for (UINT j = 0; j < job.resourcesNum; ++j)
                    {
                        const auto& r = job.resources[j];
                        auto& t = *Resource(r);
                        const bool write = r.descriptorType == nrd::DescriptorType::STORAGE_TEXTURE;
                        const auto next = write ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS :
                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                        if (t.state != next)
                        {
                            auto& barrier = barriers[n++];
                            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                            barrier.Transition = {t.resource.Get(),0,t.state,next};
                            t.state = next;
                        }
                        else if (t.written)
                        {
                            auto& barrier = barriers[n++];
                            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                            barrier.UAV.pResource = t.resource.Get();
                        }
                        t.written = write;
                    }
                    if (n) cmd->ResourceBarrier(n,barriers.data());
                    cmd->Dispatch(job.gridWidth,job.gridHeight,1);
                }
                UINT n = 0;
                for (size_t idx = 0; idx < textures.size(); ++idx)
                {
                    auto& t = textures[idx];
                    if (t.state != D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
                    {
                        auto& barrier = barriers[n++];
                        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        barrier.Transition = {t.resource.Get(),0,t.state,D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
                        t.state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                    }
                    else if (t.written || idx == 4 || (lastSun && idx == 6))
                    {
                        auto& barrier = barriers[n++];
                        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                        barrier.UAV.pResource = t.resource.Get();
                    }
                    t.written = false;
                }
                if (n) cmd->ResourceBarrier(n,barriers.data());
            }
        };

        std::unique_ptr<Runtime> runtime;
        bool failed = false, active = false;
        std::array<bool,FrameSlots> inFlight{};
    public:
        void Release()
        {
            runtime.reset();
            failed = active = false;
            inFlight.fill(false);
        }

        template<class Create>
        bool Prepare(bool enabled, bool checkerboard, bool denoiseSun, ID3D12Device* device, UINT slot, const FrameData& frame,
            UINT w, UINT h, UINT capacityW, UINT capacityH, bool reset, Create create, Log log)
        {
            // This descriptor slice has passed its fence. Other slices
            // can still reference the textures when the user toggles GI.
            inFlight[slot] = false;
            if (enabled && !failed)
            {
                try
                {
                    if (!runtime)
                    {
                        auto next = std::make_unique<Runtime>();
                        next->Init(device,capacityW,capacityH,create,log);
                        runtime = std::move(next);
                    }
                    const bool changedMode = active && (runtime->lastCheckerboard != checkerboard || runtime->lastSun != denoiseSun);
                    runtime->Prepare(device,slot,frame,w,h,reset || !active,checkerboard,denoiseSun);
                    if (!active) log("DXR NRD REBLUR_DIFFUSE enabled (checkerboard %u, sigma sun %u)",unsigned(checkerboard),unsigned(denoiseSun));
                    else if (changedMode) log("DXR NRD REBLUR_DIFFUSE checkerboard %u, sigma sun %u",unsigned(checkerboard),unsigned(denoiseSun));
                    inFlight[slot] = active = true;
                    return true;
                }
                catch (const std::exception& e)
                {
                    // Previous frame slots may still reference the instance.
                    failed = true;
                    log("DXR NRD unavailable, using built-in GI filter: %s",e.what());
                }
            }
            if (active && !enabled) log("DXR NRD REBLUR_DIFFUSE disabled");
            active = false;
            if (runtime && std::none_of(inFlight.begin(),inFlight.end(),[](bool used) { return used; }))
                runtime.reset();
            return false;
        }

        template<class Bind>
        void BindTextures(Bind bind) const
        {
            for (UINT i = 0; i < Types.size(); ++i)
                bind(i,active ? runtime->textures[i].resource.Get() : nullptr,
                    !active && Types[i] == Type::IN_NORMAL_ROUGHNESS ? DXGI_FORMAT_R16G16B16A16_FLOAT : Formats[i]);
        }

        void Record(ID3D12GraphicsCommandList* cmd, UINT slot) { runtime->Record(cmd,slot); }
    };
}
