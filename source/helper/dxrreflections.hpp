#pragma once

#include <d3d12.h>
#include <wrl/client.h>
#include <algorithm>
#include <cstring>
#include <stdexcept>
#include "dxrscene.hpp"

// Compiled from dxrreflections.hlsl (cs_6_5) by premake5 prebuildcommands into build/
#include "dxr_Trace.h"
#include "dxr_FillReflection.h"
#include "dxr_Temporal.h"
#include "dxr_Filter.h"

namespace DxrReflections
{
    namespace Protocol = RayTracingSceneProtocol;
    using Microsoft::WRL::ComPtr;
    using LogFunction = void (*)(const char*, ...);

    struct alignas(16) Constants
    {
        float clipToWorld[4][4];
        float worldToClip[4][4];
        float previousWorldToClip[4][4];
        uint32_t renderSize[2];
        uint32_t frame;
        uint32_t parity;
        float jitter[2];
        float previousJitter[2];
        float sunDirection[3];
        float sunIntensity;
        float sunColor[3];
        float ambientScale;
        float skyZenithColor[3];
        float maxRayDistance;
        float skyHorizonColor[3];
        float fullRoughness;
        float ambientColor[3];
        float glossCutoff;
        float wetness;
        float nearClip;
        float farClip;
        uint32_t flags;
        uint32_t lightCount;
        uint32_t reserved[3];
        Protocol::Light lights[Protocol::MaxLights];
    };
    static_assert(offsetof(Constants, lights) == 336);
    static_assert(sizeof(Constants) == 336 + Protocol::MaxLights * 64);

    class Pass
    {
    public:
        void Release()
        {
            psoTrace.Reset();
            psoFill.Reset();
            psoTemporal.Reset();
            psoFilter.Reset();
            rootSig.Reset();
            srvUavHeap.Reset();
            clearCpuHeap.Reset();
            constantBuffer.Reset();
            mappedConstants = nullptr;
            ReleaseSizeDependent();
            radianceCache.Reset();
            device = nullptr;
            initialized = false;
            failed = false;
            hasHistory = false;
            cacheCleared = false;
        }

        void Execute(ID3D12GraphicsCommandList* cmd, const DxrScene::Scene& scene,
            ID3D12Resource* color, ID3D12Resource* depth, ID3D12Resource* normal,
            ID3D12Resource* specular, ID3D12Resource* output,
            uint32_t width, uint32_t height, LogFunction log)
        {
            if (failed || !scene.HasTop() || !color || !depth || !normal || !specular || !output || !width || !height)
                return;
            const auto* frame = scene.Frame();
            if (!frame || (frame->Flags & Protocol::ReflectionFlags::Enabled) == 0)
                return;

            try
            {
                if (!initialized)
                    Init(scene.Device5());
                if (width != texWidth || height != texHeight)
                    CreateSizeDependent(width, height);

                const bool resetCache = !cacheCleared || (frame->Flags & Protocol::ReflectionFlags::ResetCache) != 0;
                if (resetCache)
                {
                    const UINT zeros[4] = { 0, 0, 0, 0 };
                    const auto gpuHandle = GpuHandle(13); // u6 = radianceCache
                    const auto cpuHandle = clearCpuHeap->GetCPUDescriptorHandleForHeapStart();
                    cmd->ClearUnorderedAccessViewUint(gpuHandle, cpuHandle, radianceCache.Get(), zeros, 0, nullptr);
                    UavBarrier(cmd, radianceCache.Get());
                    cacheCleared = true;
                }

                // Update constants
                Constants cb{};
                std::memcpy(cb.clipToWorld, frame->ClipToWorld, sizeof(cb.clipToWorld));
                std::memcpy(cb.worldToClip, frame->WorldToClip, sizeof(cb.worldToClip));
                std::memcpy(cb.previousWorldToClip, frame->PreviousWorldToClip, sizeof(cb.previousWorldToClip));
                cb.renderSize[0] = width;
                cb.renderSize[1] = height;
                cb.frame = frame->FrameIndex;
                cb.parity = parity;
                cb.jitter[0] = frame->Jitter[0];
                cb.jitter[1] = frame->Jitter[1];
                cb.previousJitter[0] = frame->PreviousJitter[0];
                cb.previousJitter[1] = frame->PreviousJitter[1];
                for (int i = 0; i < 3; ++i)
                {
                    cb.sunDirection[i] = frame->SunDirection[i];
                    cb.sunColor[i] = frame->SunColor[i];
                    cb.skyZenithColor[i] = frame->SkyZenithColor[i];
                    cb.skyHorizonColor[i] = frame->SkyHorizonColor[i];
                    cb.ambientColor[i] = frame->AmbientColor[i];
                }
                cb.sunIntensity = frame->SunIntensity;
                cb.ambientScale = frame->AmbientScale;
                cb.maxRayDistance = frame->MaxRayDistance;
                cb.fullRoughness = frame->FullRoughness;
                cb.glossCutoff = frame->GlossCutoff;
                cb.wetness = frame->Wetness;
                cb.nearClip = frame->NearClip;
                cb.farClip = frame->FarClip;
                cb.flags = frame->Flags;
                if (!hasHistory)
                    cb.flags &= ~Protocol::ReflectionFlags::HistoryValid;
                cb.lightCount = (std::min)(frame->LightCount, Protocol::MaxLights);
                if (cb.lightCount)
                    std::memcpy(cb.lights, frame->Lights, cb.lightCount * sizeof(Protocol::Light));
                std::memcpy(mappedConstants, &cb, sizeof(cb));

                // Write SRVs (slots 0..6) and UAVs (slots 7..14)
                WriteDescriptors(scene, color, depth, normal, specular, output);

                ID3D12DescriptorHeap* heaps[] = { srvUavHeap.Get() };
                cmd->SetDescriptorHeaps(1, heaps);
                cmd->SetComputeRootSignature(rootSig.Get());
                cmd->SetComputeRootConstantBufferView(0, constantBuffer->GetGPUVirtualAddress());
                cmd->SetComputeRootDescriptorTable(1, GpuHandle(0));
                cmd->SetComputeRootDescriptorTable(2, GpuHandle(7));

                const UINT gx = (width + 7) / 8;
                const UINT gy = (height + 7) / 8;

                cmd->SetPipelineState(psoTrace.Get());
                cmd->Dispatch(gx, gy, 1);
                UavBarrier(cmd, nullptr);

                cmd->SetPipelineState(psoFill.Get());
                cmd->Dispatch(gx, gy, 1);
                UavBarrier(cmd, nullptr);

                cmd->SetPipelineState(psoTemporal.Get());
                cmd->Dispatch(gx, gy, 1);
                UavBarrier(cmd, nullptr);

                cmd->SetPipelineState(psoFilter.Get());
                cmd->Dispatch(gx, gy, 1);
                UavBarrier(cmd, output);

                parity ^= 1u;
                hasHistory = true;
            }
            catch (const std::exception& ex)
            {
                failed = true;
                log("DXR reflections disabled: %s", ex.what());
            }
        }

    private:
        static constexpr UINT RadianceWidth = 2048;
        static constexpr UINT RadianceHeight = 1024;
        static constexpr UINT DescriptorCount = 16;

        ID3D12Device5* device = nullptr;
        ComPtr<ID3D12RootSignature> rootSig;
        ComPtr<ID3D12PipelineState> psoTrace, psoFill, psoTemporal, psoFilter;
        ComPtr<ID3D12DescriptorHeap> srvUavHeap, clearCpuHeap;
        ComPtr<ID3D12Resource> constantBuffer;
        void* mappedConstants = nullptr;

        ComPtr<ID3D12Resource> reflectionRaw, reflectionGuide;
        ComPtr<ID3D12Resource> historyA, historyB, geometryA, geometryB;
        ComPtr<ID3D12Resource> radianceCache;

        UINT descriptorSize = 0;
        uint32_t texWidth = 0, texHeight = 0;
        uint32_t parity = 0;
        bool initialized = false;
        bool failed = false;
        bool hasHistory = false;
        bool cacheCleared = false;

        static void Check(HRESULT hr, const char* msg)
        {
            if (FAILED(hr))
                throw std::runtime_error(msg);
        }

        D3D12_CPU_DESCRIPTOR_HANDLE CpuHandle(UINT index) const
        {
            auto h = srvUavHeap->GetCPUDescriptorHandleForHeapStart();
            h.ptr += SIZE_T(index) * descriptorSize;
            return h;
        }

        D3D12_GPU_DESCRIPTOR_HANDLE GpuHandle(UINT index) const
        {
            auto h = srvUavHeap->GetGPUDescriptorHandleForHeapStart();
            h.ptr += UINT64(index) * descriptorSize;
            return h;
        }

        static void UavBarrier(ID3D12GraphicsCommandList* cmd, ID3D12Resource* resource)
        {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            b.UAV.pResource = resource;
            cmd->ResourceBarrier(1, &b);
        }

        ComPtr<ID3D12Resource> CreateUavTexture(UINT w, UINT h, DXGI_FORMAT fmt)
        {
            const D3D12_HEAP_PROPERTIES heap{ D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1 };
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            desc.Width = w;
            desc.Height = h;
            desc.DepthOrArraySize = 1;
            desc.MipLevels = 1;
            desc.Format = fmt;
            desc.SampleDesc.Count = 1;
            desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            ComPtr<ID3D12Resource> tex;
            Check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&tex)),
                "could not create DXR reflection texture");
            return tex;
        }

        ComPtr<ID3D12PipelineState> CreateComputePso(const unsigned char* bytecode, size_t size)
        {
            D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
            desc.pRootSignature = rootSig.Get();
            desc.CS = { bytecode, size };
            ComPtr<ID3D12PipelineState> pso;
            Check(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pso)), "could not create DXR compute PSO");
            return pso;
        }

        void Init(ID3D12Device5* dev)
        {
            device = dev;
            descriptorSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

            // Root signature: b0 CBV + t0..t6 SRV table + u0..u7 UAV table
            D3D12_DESCRIPTOR_RANGE srvRange{};
            srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            srvRange.NumDescriptors = 7;
            srvRange.BaseShaderRegister = 0;

            D3D12_DESCRIPTOR_RANGE uavRange{};
            uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            uavRange.NumDescriptors = 8;
            uavRange.BaseShaderRegister = 0;

            D3D12_ROOT_PARAMETER params[3]{};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            params[0].Descriptor.ShaderRegister = 0;
            params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[1].DescriptorTable = { 1, &srvRange };
            params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[2].DescriptorTable = { 1, &uavRange };
            params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

            D3D12_ROOT_SIGNATURE_DESC rsDesc{};
            rsDesc.NumParameters = 3;
            rsDesc.pParameters = params;
            ComPtr<ID3DBlob> blob, err;
            Check(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err), "could not serialize DXR root signature");
            Check(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&rootSig)), "could not create DXR root signature");

            psoTrace = CreateComputePso(DxrTraceShader, sizeof(DxrTraceShader));
            psoFill = CreateComputePso(DxrFillReflectionShader, sizeof(DxrFillReflectionShader));
            psoTemporal = CreateComputePso(DxrTemporalShader, sizeof(DxrTemporalShader));
            psoFilter = CreateComputePso(DxrFilterShader, sizeof(DxrFilterShader));

            D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
            heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            heapDesc.NumDescriptors = DescriptorCount;
            heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            Check(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&srvUavHeap)), "could not create DXR descriptor heap");

            heapDesc.NumDescriptors = 1;
            heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
            Check(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&clearCpuHeap)), "could not create DXR clear heap");

            // Constant buffer (256-byte aligned)
            const UINT64 cbSize = (sizeof(Constants) + 255) & ~UINT64(255);
            const D3D12_HEAP_PROPERTIES uploadHeap{ D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1 };
            D3D12_RESOURCE_DESC cbDesc{};
            cbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            cbDesc.Width = cbSize;
            cbDesc.Height = 1;
            cbDesc.DepthOrArraySize = 1;
            cbDesc.MipLevels = 1;
            cbDesc.SampleDesc.Count = 1;
            cbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            Check(device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &cbDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&constantBuffer)),
                "could not create DXR constant buffer");
            const D3D12_RANGE noRead{ 0, 0 };
            Check(constantBuffer->Map(0, &noRead, &mappedConstants), "could not map DXR constant buffer");

            radianceCache = CreateUavTexture(RadianceWidth, RadianceHeight, DXGI_FORMAT_R32_UINT);
            D3D12_UNORDERED_ACCESS_VIEW_DESC cacheUav{};
            cacheUav.Format = DXGI_FORMAT_R32_UINT;
            cacheUav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            device->CreateUnorderedAccessView(radianceCache.Get(), nullptr, &cacheUav, clearCpuHeap->GetCPUDescriptorHandleForHeapStart());
            device->CreateUnorderedAccessView(radianceCache.Get(), nullptr, &cacheUav, CpuHandle(13));
            cacheCleared = false;
            initialized = true;
        }

        void ReleaseSizeDependent()
        {
            reflectionRaw.Reset();
            reflectionGuide.Reset();
            historyA.Reset();
            historyB.Reset();
            geometryA.Reset();
            geometryB.Reset();
            texWidth = texHeight = 0;
            hasHistory = false;
        }

        void CreateSizeDependent(uint32_t w, uint32_t h)
        {
            ReleaseSizeDependent();
            reflectionRaw = CreateUavTexture(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT);
            reflectionGuide = CreateUavTexture(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT);
            historyA = CreateUavTexture(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT);
            historyB = CreateUavTexture(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT);
            geometryA = CreateUavTexture(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT);
            geometryB = CreateUavTexture(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT);
            texWidth = w;
            texHeight = h;
            hasHistory = false;
        }

        void WriteDescriptors(const DxrScene::Scene& scene, ID3D12Resource* color, ID3D12Resource* depth,
            ID3D12Resource* normal, ID3D12Resource* specular, ID3D12Resource* output)
        {
            // t0: TLAS
            D3D12_SHADER_RESOURCE_VIEW_DESC tlasSrv{};
            tlasSrv.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
            tlasSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            tlasSrv.RaytracingAccelerationStructure.Location = scene.Top()->GetGPUVirtualAddress();
            device->CreateShaderResourceView(nullptr, &tlasSrv, CpuHandle(0));

            auto makeTexSrv = [&](UINT slot, ID3D12Resource* res, DXGI_FORMAT fmt)
            {
                D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
                desc.Format = fmt;
                desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                desc.Texture2D.MipLevels = 1;
                device->CreateShaderResourceView(res, &desc, CpuHandle(slot));
            };
            makeTexSrv(1, depth, DXGI_FORMAT_R32_FLOAT);
            makeTexSrv(2, color, DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexSrv(3, normal, DXGI_FORMAT_B8G8R8A8_UNORM);
            makeTexSrv(4, specular, DXGI_FORMAT_B8G8R8A8_UNORM);

            auto makeRawSrv = [&](UINT slot, ID3D12Resource* res, UINT words)
            {
                D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
                desc.Format = DXGI_FORMAT_R32_TYPELESS;
                desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                desc.Buffer.NumElements = (std::max)(words, UINT(1));
                desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
                device->CreateShaderResourceView(res, &desc, CpuHandle(slot));
            };
            makeRawSrv(5, scene.SurfaceNormals(), scene.SurfaceNormalWords());
            makeRawSrv(6, scene.InstanceMetaBuffer(), scene.PlacedInstances() * 4);

            auto makeTexUav = [&](UINT slot, ID3D12Resource* res, DXGI_FORMAT fmt)
            {
                D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
                desc.Format = fmt;
                desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                device->CreateUnorderedAccessView(res, nullptr, &desc, CpuHandle(slot));
            };
            makeTexUav(7, reflectionRaw.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(8, reflectionGuide.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(9, historyA.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(10, historyB.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(11, geometryA.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(12, geometryB.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
            makeTexUav(13, radianceCache.Get(), DXGI_FORMAT_R32_UINT);
            makeTexUav(14, output, DXGI_FORMAT_R16G16B16A16_FLOAT);
        }
    };
}
