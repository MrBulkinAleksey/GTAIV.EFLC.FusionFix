#pragma once

// Dynamic DX12 backend for NVIDIA Real-Time Denoisers (NRD v4.9.4, RELAX_DIFFUSE_SPECULAR).
// Loads NRD.dll at runtime from the helper's directory; if NRD.dll is absent or fails to
// initialize, the renderer automatically falls back to its built-in 3-pass SVGF denoiser.

#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "../../external/nrd/Include/NRD.h"

namespace DxrNrd
{
    using Microsoft::WRL::ComPtr;

    inline DXGI_FORMAT ToDxgiFormat(nrd::Format fmt)
    {
        switch (fmt)
        {
            case nrd::Format::R8_UNORM:             return DXGI_FORMAT_R8_UNORM;
            case nrd::Format::R8_SNORM:             return DXGI_FORMAT_R8_SNORM;
            case nrd::Format::R8_UINT:              return DXGI_FORMAT_R8_UINT;
            case nrd::Format::R8_SINT:              return DXGI_FORMAT_R8_SINT;
            case nrd::Format::RG8_UNORM:            return DXGI_FORMAT_R8G8_UNORM;
            case nrd::Format::RG8_SNORM:            return DXGI_FORMAT_R8G8_SNORM;
            case nrd::Format::RG8_UINT:             return DXGI_FORMAT_R8G8_UINT;
            case nrd::Format::RG8_SINT:             return DXGI_FORMAT_R8G8_SINT;
            case nrd::Format::RGBA8_UNORM:          return DXGI_FORMAT_R8G8B8A8_UNORM;
            case nrd::Format::RGBA8_SNORM:          return DXGI_FORMAT_R8G8B8A8_SNORM;
            case nrd::Format::RGBA8_UINT:           return DXGI_FORMAT_R8G8B8A8_UINT;
            case nrd::Format::RGBA8_SINT:           return DXGI_FORMAT_R8G8B8A8_SINT;
            case nrd::Format::RGBA8_SRGB:           return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
            case nrd::Format::R16_UNORM:            return DXGI_FORMAT_R16_UNORM;
            case nrd::Format::R16_SNORM:            return DXGI_FORMAT_R16_SNORM;
            case nrd::Format::R16_UINT:             return DXGI_FORMAT_R16_UINT;
            case nrd::Format::R16_SINT:             return DXGI_FORMAT_R16_SINT;
            case nrd::Format::R16_SFLOAT:           return DXGI_FORMAT_R16_FLOAT;
            case nrd::Format::RG16_UNORM:           return DXGI_FORMAT_R16G16_UNORM;
            case nrd::Format::RG16_SNORM:           return DXGI_FORMAT_R16G16_SNORM;
            case nrd::Format::RG16_UINT:            return DXGI_FORMAT_R16G16_UINT;
            case nrd::Format::RG16_SINT:            return DXGI_FORMAT_R16G16_SINT;
            case nrd::Format::RG16_SFLOAT:          return DXGI_FORMAT_R16G16_FLOAT;
            case nrd::Format::RGBA16_UNORM:         return DXGI_FORMAT_R16G16B16A16_UNORM;
            case nrd::Format::RGBA16_SNORM:         return DXGI_FORMAT_R16G16B16A16_SNORM;
            case nrd::Format::RGBA16_UINT:          return DXGI_FORMAT_R16G16B16A16_UINT;
            case nrd::Format::RGBA16_SINT:          return DXGI_FORMAT_R16G16B16A16_SINT;
            case nrd::Format::RGBA16_SFLOAT:        return DXGI_FORMAT_R16G16B16A16_FLOAT;
            case nrd::Format::R32_UINT:             return DXGI_FORMAT_R32_UINT;
            case nrd::Format::R32_SINT:             return DXGI_FORMAT_R32_SINT;
            case nrd::Format::R32_SFLOAT:           return DXGI_FORMAT_R32_FLOAT;
            case nrd::Format::RG32_UINT:            return DXGI_FORMAT_R32G32_UINT;
            case nrd::Format::RG32_SINT:            return DXGI_FORMAT_R32G32_SINT;
            case nrd::Format::RG32_SFLOAT:          return DXGI_FORMAT_R32G32_FLOAT;
            case nrd::Format::RGB32_UINT:           return DXGI_FORMAT_R32G32B32_UINT;
            case nrd::Format::RGB32_SINT:           return DXGI_FORMAT_R32G32B32_SINT;
            case nrd::Format::RGB32_SFLOAT:         return DXGI_FORMAT_R32G32B32_FLOAT;
            case nrd::Format::RGBA32_UINT:          return DXGI_FORMAT_R32G32B32A32_UINT;
            case nrd::Format::RGBA32_SINT:          return DXGI_FORMAT_R32G32B32A32_SINT;
            case nrd::Format::RGBA32_SFLOAT:        return DXGI_FORMAT_R32G32B32A32_FLOAT;
            case nrd::Format::R10_G10_B10_A2_UNORM: return DXGI_FORMAT_R10G10B10A2_UNORM;
            case nrd::Format::R10_G10_B10_A2_UINT:  return DXGI_FORMAT_R10G10B10A2_UINT;
            case nrd::Format::R11_G11_B10_UFLOAT:   return DXGI_FORMAT_R11G11B10_FLOAT;
            case nrd::Format::R9_G9_B9_E5_UFLOAT:   return DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
            default:                                return DXGI_FORMAT_UNKNOWN;
        }
    }

    struct TrackedTexture
    {
        ComPtr<ID3D12Resource> resource;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    };

    struct PipelineEntry
    {
        ComPtr<ID3D12RootSignature> rootSig;
        ComPtr<ID3D12PipelineState> pso;
        bool hasConstantData = false;
        std::vector<nrd::ResourceRangeDesc> ranges;
    };

    template <UINT kRingSlots>
    class Denoiser
    {
    public:
        static constexpr nrd::Identifier kRelaxId = 1u;
        static constexpr nrd::Identifier kSigmaId = 2u;

        // External I/O textures owned by this wrapper so PrepareNrd/ResolveNrd
        // can bind them directly as UAVs/SRVs.
        TrackedTexture inMv;               // RG16F: 2D screen-space UV motion (prevUV - currUV)
        TrackedTexture inNormalRoughness;  // RGBA16F: (worldNormal.xyz, linearRoughness)
        TrackedTexture inViewZ;            // R32F: linear view-space depth (+Z forward)
        TrackedTexture inDiffRadHit;       // RGBA16F: demodulated diffuse radiance + hitDist
        TrackedTexture inSpecRadHit;       // RGBA16F: specular radiance + hitDist
        TrackedTexture inPenumbra;         // R16F: SIGMA sun penumbra distance
        TrackedTexture outDiffRadHit;      // RGBA16F: denoised demodulated diffuse
        TrackedTexture outSpecRadHit;      // RGBA16F: denoised specular
        TrackedTexture outShadow;          // R8_UNORM: SIGMA denoised sun shadow

        ~Denoiser()
        {
            Shutdown();
        }

        template <typename LogFn>
        bool Initialize(ID3D12Device* dev, UINT width, UINT height, LogFn&& log)
        {
            if (failed.load(std::memory_order_acquire)) return false;
            if (initRunning.load(std::memory_order_acquire)) return false;
            if (initThread.joinable()) initThread.join();
            if (failed.load(std::memory_order_acquire)) return false;
            if (ready.load(std::memory_order_acquire) && poolWidth == width && poolHeight == height) return true;
            device = dev;
            if (!attempted)
            {
                attempted = true;
                initRunning.store(true, std::memory_order_release);
                auto logCopy = log;
                initThread = std::thread([this, dev, width, height, logCopy]() mutable
                {
                    const bool ok = InitializeSync(dev, width, height, logCopy);
                    if (!ok) failed.store(true, std::memory_order_release);
                    initRunning.store(false, std::memory_order_release);
                });
                return false;
            }
            if (!ResizePools(width, height, log))
            {
                Shutdown();
                failed.store(true, std::memory_order_release);
                return false;
            }
            ready.store(true, std::memory_order_release);
            hasPrevMatrices = false;
            return true;
        }

        template <typename LogFn>
        bool InitializeSync(ID3D12Device* dev, UINT width, UINT height, LogFn&& log)
        {
            device = dev;
            if (!LoadLibraryAndSymbols(log))
                return false;
            const nrd::LibraryDesc& lib = pGetLibraryDesc();
            log("NRD v%u.%u.%u loaded (normalEnc=%u, roughEnc=%u)",
                lib.versionMajor, lib.versionMinor, lib.versionBuild,
                unsigned(lib.normalEncoding), unsigned(lib.roughnessEncoding));
            if (lib.normalEncoding != nrd::NormalEncoding::RGBA16_SNORM ||
                lib.roughnessEncoding != nrd::RoughnessEncoding::LINEAR)
            {
                log("NRD encoding mismatch (expected RGBA16_SNORM=4, LINEAR=1); falling back to SVGF");
                return false;
            }
            nrd::DenoiserDesc denoiserDescs[2]{};
            denoiserDescs[0].identifier = kRelaxId;
            denoiserDescs[0].denoiser = nrd::Denoiser::RELAX_DIFFUSE_SPECULAR;
            denoiserDescs[1].identifier = kSigmaId;
            denoiserDescs[1].denoiser = nrd::Denoiser::SIGMA_SHADOW;
            nrd::InstanceCreationDesc createDesc{};
            createDesc.denoisers = denoiserDescs;
            createDesc.denoisersNum = 2;
            if (pCreateInstance(createDesc, instance) != nrd::Result::SUCCESS || !instance)
            {
                log("NRD CreateInstance failed; falling back to SVGF");
                return false;
            }
            if (!CreatePipelines(log) || !CreateDescriptorAndCbHeaps(log) || !ResizePools(width, height, log))
            {
                ReleaseResources();
                return false;
            }
            hasPrevMatrices = false;
            ready.store(true, std::memory_order_release);
            return true;
        }

        void Shutdown()
        {
            if (initThread.joinable()) initThread.join();
            ReleaseResources();
            attempted = false;
            failed.store(false, std::memory_order_release);
            hasPrevMatrices = false;
        }

        void ReleaseResources()
        {
            ready.store(false, std::memory_order_release);
            if (cbMapped && cbBuffer)
            {
                cbBuffer->Unmap(0, nullptr);
                cbMapped = nullptr;
            }
            cbBuffer.Reset();
            descHeap.Reset();
            pipelines.clear();
            permanentPool.clear();
            transientPool.clear();
            inMv = {};
            inNormalRoughness = {};
            inViewZ = {};
            inDiffRadHit = {};
            inSpecRadHit = {};
            inPenumbra = {};
            outDiffRadHit = {};
            outSpecRadHit = {};
            outShadow = {};
            if (instance && pDestroyInstance)
            {
                pDestroyInstance(*instance);
                instance = nullptr;
            }
            if (module)
            {
                FreeLibrary(module);
                module = nullptr;
            }
        }

        template<class Size>
        double TextureStorage(Size size) const
        {
            double total = size(inMv.resource)+size(inNormalRoughness.resource)+size(inViewZ.resource)+
                size(inDiffRadHit.resource)+size(inSpecRadHit.resource)+size(inPenumbra.resource)+
                size(outDiffRadHit.resource)+size(outSpecRadHit.resource)+size(outShadow.resource);
            for (const auto& t : permanentPool) total += size(t.resource);
            for (const auto& t : transientPool) total += size(t.resource);
            return total;
        }

        // Transition an external NRD texture to the desired state (used by PrepareNrd / ResolveNrd).
        void TransitionExternal(ID3D12GraphicsCommandList* cmd, TrackedTexture& tex, D3D12_RESOURCE_STATES target)
        {
            if (!tex.resource) return;
            if (tex.state == target)
            {
                if (target == D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
                {
                    D3D12_RESOURCE_BARRIER b{};
                    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                    b.UAV.pResource = tex.resource.Get();
                    cmd->ResourceBarrier(1, &b);
                }
                return;
            }
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = tex.resource.Get();
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = tex.state;
            b.Transition.StateAfter = target;
            cmd->ResourceBarrier(1, &b);
            tex.state = target;
        }

        // Run NRD RELAX_DIFFUSE_SPECULAR on the prepared input textures.
        // Caller must re-bind its own descriptor heap and root signature afterwards.
        bool Denoise(
            ID3D12GraphicsCommandList* cmd,
            const float worldToClipRowMajor[4][4],
            const float clipToRelWorldRowMajor[4][4],
            const float eyePos[3],
            const float sunDir[3],
            const float jitterPx[2],
            const float prevJitterPx[2],
            UINT width,
            UINT height,
            uint32_t frameIndex, UINT ringSlot,
            bool resetHistory,
            float maxRayDist, bool responsive)
        {
            if (!ready || !instance || width > poolWidth || height > poolHeight || ringSlot >= kRingSlots) return false;
            resetHistory |= !hasPrevMatrices || lastNrdFrame + 1u != frameIndex;

            float worldToViewCol[16]{};
            float viewToClipCol[16]{};
            BuildNrdMatrices(worldToClipRowMajor, clipToRelWorldRowMajor, eyePos,
                worldToViewCol, viewToClipCol);

            if (resetHistory)
            {
                std::memcpy(prevWorldToViewCol, worldToViewCol, sizeof(worldToViewCol));
                std::memcpy(prevViewToClipCol, viewToClipCol, sizeof(viewToClipCol));
            }

            nrd::CommonSettings common{};
            std::memcpy(common.viewToClipMatrix, viewToClipCol, sizeof(viewToClipCol));
            std::memcpy(common.viewToClipMatrixPrev, prevViewToClipCol, sizeof(prevViewToClipCol));
            std::memcpy(common.worldToViewMatrix, worldToViewCol, sizeof(worldToViewCol));
            std::memcpy(common.worldToViewMatrixPrev, prevWorldToViewCol, sizeof(prevWorldToViewCol));
            common.motionVectorScale[0] = 1.0f;
            common.motionVectorScale[1] = 1.0f;
            common.motionVectorScale[2] = 0.0f;
            // The input jitter describes content displacement. Camera rays
            // sample pixel - jitter, and NRD expects the sample displacement.
            for (unsigned axis = 0; axis < 2; ++axis)
            {
                common.cameraJitter[axis] = std::clamp(-jitterPx[axis], -0.5f, 0.5f);
                common.cameraJitterPrev[axis] = resetHistory ? common.cameraJitter[axis] :
                    std::clamp(-prevJitterPx[axis], -0.5f, 0.5f);
                common.resourceSizePrev[axis] = common.resourceSize[axis] = uint16_t(axis ? poolHeight : poolWidth);
                common.rectSize[axis] = uint16_t(axis ? height : width);
                common.rectSizePrev[axis] = resetHistory ? common.rectSize[axis] : prevRect[axis];
            }
            common.viewZScale = 1.0f;
            common.denoisingRange = (std::max)(100.0f, maxRayDist);
            common.disocclusionThreshold = responsive ? 0.01f : 0.015f;
            common.frameIndex = frameIndex;
            common.accumulationMode = resetHistory
                ? nrd::AccumulationMode::CLEAR_AND_RESTART
                : nrd::AccumulationMode::CONTINUE;
            common.isMotionVectorInWorldSpace = false;

            hasPrevMatrices = false;
            if (pSetCommonSettings(*instance, common) != nrd::Result::SUCCESS) return false;

            nrd::RelaxSettings relax{};
            relax.diffuseMaxAccumulatedFrameNum = 28;
            relax.specularMaxAccumulatedFrameNum = 16;
            relax.diffuseMaxFastAccumulatedFrameNum = 6;
            relax.specularMaxFastAccumulatedFrameNum = 4;
            relax.historyFixFrameNum = 3;
            relax.diffusePrepassBlurRadius = 28.0f;
            relax.specularPrepassBlurRadius = 10.0f;
            relax.atrousIterationNum = 3;
            relax.diffusePhiLuminance = 2.0f;
            relax.specularPhiLuminance = 0.75f;
            relax.depthThreshold = 0.005f;
            relax.hitDistanceReconstructionMode = nrd::HitDistanceReconstructionMode::AREA_3X3;
            relax.enableAntiFirefly = true;
            if (responsive)
            {
                relax.diffuseMaxAccumulatedFrameNum = 16;
                relax.specularMaxAccumulatedFrameNum = 8;
                relax.diffuseMaxFastAccumulatedFrameNum = 4;
                relax.specularMaxFastAccumulatedFrameNum = 2;
                relax.diffusePrepassBlurRadius = 20.0f;
                relax.specularPrepassBlurRadius = 6.0f;
            }
            if (pSetDenoiserSettings(*instance, kRelaxId, &relax) != nrd::Result::SUCCESS) return false;

            nrd::SigmaSettings sigma{};
            sigma.lightDirection[0] = sunDir[0];
            sigma.lightDirection[1] = sunDir[1];
            sigma.lightDirection[2] = sunDir[2];
            sigma.planeDistanceSensitivity = 0.008f;
            sigma.stabilizationStrength = responsive ? 0.65f : 0.85f;
            if (pSetDenoiserSettings(*instance, kSigmaId, &sigma) != nrd::Result::SUCCESS) return false;

            const nrd::Identifier ids[] = { kRelaxId, kSigmaId };
            const nrd::DispatchDesc* dispatches = nullptr;
            uint32_t dispatchCount = 0;
            if (pGetComputeDispatches(*instance, ids, 2, dispatches, dispatchCount) != nrd::Result::SUCCESS || !dispatchCount || !dispatches)
                return false;

            // Validate the entire list before recording any transitions or partial writes.
            uint64_t bytes = 0, descriptors = 0;
            bool writesDiffuse = false, writesSpecular = false, writesShadow = false;
            for (uint32_t di = 0; di < dispatchCount; ++di)
            {
                const auto& d = dispatches[di];
                if (d.pipelineIndex >= pipelines.size() || !d.gridWidth || !d.gridHeight ||
                    (d.resourcesNum && !d.resources)) return false;
                const auto& pipe = pipelines[d.pipelineIndex];
                if (!pipe.pso || !pipe.rootSig) return false;
                if (pipe.hasConstantData && (!d.constantBufferDataMatchesPreviousDispatch || !bytes))
                {
                    if (!d.constantBufferData || !d.constantBufferDataSize) return false;
                    bytes += (uint64_t(d.constantBufferDataSize) + 255ull) & ~255ull;
                    if (bytes > kCbBytesPerFrame) return false;
                }
                uint32_t ri = 0;
                for (const auto& range : pipe.ranges)
                {
                    descriptors += range.descriptorsNum;
                    if (descriptors > kDescsPerFrame) return false;
                    for (uint32_t k = 0; k < range.descriptorsNum; ++k, ++ri)
                    {
                        if (ri >= d.resourcesNum || d.resources[ri].descriptorType != range.descriptorType) return false;
                        auto* tex = ResolveResource(d.resources[ri]);
                        if (!tex || !tex->resource) return false;
                        if (range.descriptorType == nrd::DescriptorType::STORAGE_TEXTURE)
                        {
                            writesDiffuse |= tex == &outDiffRadHit;
                            writesSpecular |= tex == &outSpecRadHit;
                            writesShadow |= tex == &outShadow;
                        }
                    }
                }
                if (ri != d.resourcesNum) return false;
            }

            if (!writesDiffuse || !writesSpecular || !writesShadow) return false;
            ID3D12DescriptorHeap* heaps[] = { descHeap.Get() };
            cmd->SetDescriptorHeaps(1, heaps);

            // The host waits on this allocator slot, even across skipped scene frames.
            uint32_t descCursor = ringSlot * kDescsPerFrame;
            uint32_t cbOffset = ringSlot * kCbBytesPerFrame;
            D3D12_GPU_VIRTUAL_ADDRESS lastCbAddr = 0;

            std::vector<D3D12_RESOURCE_BARRIER> barriers;
            barriers.reserve(16);

            for (uint32_t di = 0; di < dispatchCount; ++di)
            {
                const nrd::DispatchDesc& d = dispatches[di];
                const PipelineEntry& pipe = pipelines[d.pipelineIndex];

                barriers.clear();
                for (uint32_t ri = 0; ri < d.resourcesNum; ++ri)
                {
                    TrackedTexture* tex = ResolveResource(d.resources[ri]);
                    const D3D12_RESOURCE_STATES needed =
                        (d.resources[ri].descriptorType == nrd::DescriptorType::STORAGE_TEXTURE)
                            ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS
                            : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                    if (tex->state != needed)
                    {
                        D3D12_RESOURCE_BARRIER b{};
                        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        b.Transition.pResource = tex->resource.Get();
                        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                        b.Transition.StateBefore = tex->state;
                        b.Transition.StateAfter = needed;
                        barriers.push_back(b);
                        tex->state = needed;
                    }
                    else if (needed == D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
                    {
                        D3D12_RESOURCE_BARRIER b{};
                        b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                        b.UAV.pResource = tex->resource.Get();
                        barriers.push_back(b);
                    }
                }
                if (!barriers.empty())
                    cmd->ResourceBarrier(UINT(barriers.size()), barriers.data());

                cmd->SetComputeRootSignature(pipe.rootSig.Get());
                cmd->SetPipelineState(pipe.pso.Get());

                UINT rootParam = 0;
                if (pipe.hasConstantData)
                {
                    if (d.constantBufferDataSize > 0 && (!d.constantBufferDataMatchesPreviousDispatch || lastCbAddr == 0))
                    {
                        const uint32_t aligned = (d.constantBufferDataSize + 255u) & ~255u;
                        std::memcpy(cbMapped + cbOffset, d.constantBufferData, d.constantBufferDataSize);
                        lastCbAddr = cbBuffer->GetGPUVirtualAddress() + cbOffset;
                        cbOffset += aligned;
                    }
                    cmd->SetComputeRootConstantBufferView(rootParam++, lastCbAddr);
                }

                uint32_t resIdx = 0;
                for (const auto& range : pipe.ranges)
                {
                    const D3D12_GPU_DESCRIPTOR_HANDLE tableGpu = {
                        descHeap->GetGPUDescriptorHandleForHeapStart().ptr + SIZE_T(descCursor) * descStride
                    };
                    for (uint32_t k = 0; k < range.descriptorsNum && resIdx < d.resourcesNum; ++k, ++resIdx)
                    {
                        const D3D12_CPU_DESCRIPTOR_HANDLE cpu = {
                            descHeap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(descCursor++) * descStride
                        };
                        TrackedTexture* tex = ResolveResource(d.resources[resIdx]);
                        if (range.descriptorType == nrd::DescriptorType::STORAGE_TEXTURE)
                        {
                            D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
                            uav.Format = tex ? tex->format : DXGI_FORMAT_R16G16B16A16_FLOAT;
                            uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                            device->CreateUnorderedAccessView(tex ? tex->resource.Get() : nullptr, nullptr, &uav, cpu);
                        }
                        else
                        {
                            D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
                            srv.Format = tex ? tex->format : DXGI_FORMAT_R16G16B16A16_FLOAT;
                            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                            srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                            srv.Texture2D.MipLevels = 1;
                            device->CreateShaderResourceView(tex ? tex->resource.Get() : nullptr, &srv, cpu);
                        }
                    }
                    cmd->SetComputeRootDescriptorTable(rootParam++, tableGpu);
                }

                cmd->Dispatch(d.gridWidth, d.gridHeight, 1);
            }

            // Ensure final outputs are visible as SRVs for ResolveNrd.
            TransitionExternal(cmd, outDiffRadHit, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            TransitionExternal(cmd, outSpecRadHit, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            TransitionExternal(cmd, outShadow, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            std::memcpy(prevWorldToViewCol, worldToViewCol, sizeof(worldToViewCol));
            std::memcpy(prevViewToClipCol, viewToClipCol, sizeof(viewToClipCol));
            lastNrdFrame = frameIndex;
            prevRect[0] = common.rectSize[0];
            prevRect[1] = common.rectSize[1];
            hasPrevMatrices = true;
            return true;
        }

    private:
        static constexpr uint32_t kDescsPerFrame = 4096u;
        static constexpr uint32_t kCbBytesPerFrame = 65536u;

        using CreateInstanceFn = nrd::Result(NRD_CALL*)(const nrd::InstanceCreationDesc&, nrd::Instance*&);
        using DestroyInstanceFn = void(NRD_CALL*)(nrd::Instance&);
        using GetLibraryDescFn = const nrd::LibraryDesc&(NRD_CALL*)();
        using GetInstanceDescFn = const nrd::InstanceDesc&(NRD_CALL*)(const nrd::Instance&);
        using SetCommonSettingsFn = nrd::Result(NRD_CALL*)(nrd::Instance&, const nrd::CommonSettings&);
        using SetDenoiserSettingsFn = nrd::Result(NRD_CALL*)(nrd::Instance&, nrd::Identifier, const void*);
        using GetComputeDispatchesFn = nrd::Result(NRD_CALL*)(nrd::Instance&, const nrd::Identifier*, uint32_t, const nrd::DispatchDesc*&, uint32_t&);

        HMODULE module = nullptr;
        CreateInstanceFn pCreateInstance = nullptr;
        DestroyInstanceFn pDestroyInstance = nullptr;
        GetLibraryDescFn pGetLibraryDesc = nullptr;
        GetInstanceDescFn pGetInstanceDesc = nullptr;
        SetCommonSettingsFn pSetCommonSettings = nullptr;
        SetDenoiserSettingsFn pSetDenoiserSettings = nullptr;
        GetComputeDispatchesFn pGetComputeDispatches = nullptr;

        ID3D12Device* device = nullptr;
        nrd::Instance* instance = nullptr;
        bool attempted = false;
        std::atomic<bool> ready{ false };
        std::atomic<bool> failed{ false };
        std::atomic<bool> initRunning{ false };
        std::thread initThread;
        UINT poolWidth = 0;
        UINT poolHeight = 0;

        std::vector<PipelineEntry> pipelines;
        std::vector<TrackedTexture> permanentPool;
        std::vector<TrackedTexture> transientPool;

        ComPtr<ID3D12DescriptorHeap> descHeap;
        UINT descStride = 0;
        ComPtr<ID3D12Resource> cbBuffer;
        uint8_t* cbMapped = nullptr;

        bool hasPrevMatrices = false;
        uint32_t lastNrdFrame = 0;
        uint16_t prevRect[2]{};
        float prevWorldToViewCol[16]{};
        float prevViewToClipCol[16]{};

        template <typename LogFn>
        bool LoadLibraryAndSymbols(LogFn&& log)
        {
            wchar_t exePath[MAX_PATH]{};
            if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) > 0)
            {
                std::wstring dir(exePath);
                const size_t slash = dir.find_last_of(L"\\/");
                if (slash != std::wstring::npos)
                {
                    std::wstring localDll = dir.substr(0, slash + 1) + L"NRD.dll";
                    module = LoadLibraryW(localDll.c_str());
                }
            }
            if (!module)
                module = LoadLibraryW(L"NRD.dll");
            if (!module)
            {
                log("NRD.dll not found next to helper; using built-in 3-pass SVGF denoiser");
                return false;
            }
            auto load = [&](const char* name) { return GetProcAddress(module, name); };
            pCreateInstance = reinterpret_cast<CreateInstanceFn>(load("CreateInstance"));
            pDestroyInstance = reinterpret_cast<DestroyInstanceFn>(load("DestroyInstance"));
            pGetLibraryDesc = reinterpret_cast<GetLibraryDescFn>(load("GetLibraryDesc"));
            pGetInstanceDesc = reinterpret_cast<GetInstanceDescFn>(load("GetInstanceDesc"));
            pSetCommonSettings = reinterpret_cast<SetCommonSettingsFn>(load("SetCommonSettings"));
            pSetDenoiserSettings = reinterpret_cast<SetDenoiserSettingsFn>(load("SetDenoiserSettings"));
            pGetComputeDispatches = reinterpret_cast<GetComputeDispatchesFn>(load("GetComputeDispatches"));
            if (!pCreateInstance || !pDestroyInstance || !pGetLibraryDesc || !pGetInstanceDesc ||
                !pSetCommonSettings || !pSetDenoiserSettings || !pGetComputeDispatches)
            {
                log("NRD.dll is missing required entry points; using built-in SVGF");
                return false;
            }
            return true;
        }

        template <typename LogFn>
        bool CreatePipelines(LogFn&& log)
        {
            const nrd::InstanceDesc& desc = pGetInstanceDesc(*instance);
            std::vector<D3D12_STATIC_SAMPLER_DESC> samplers;
            samplers.reserve(desc.samplersNum);
            for (uint32_t i = 0; i < desc.samplersNum; ++i)
            {
                D3D12_STATIC_SAMPLER_DESC s{};
                s.Filter = (desc.samplers[i] == nrd::Sampler::LINEAR_CLAMP)
                    ? D3D12_FILTER_MIN_MAG_MIP_LINEAR
                    : D3D12_FILTER_MIN_MAG_MIP_POINT;
                s.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
                s.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
                s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
                s.MaxLOD = D3D12_FLOAT32_MAX;
                s.ShaderRegister = desc.samplersBaseRegisterIndex + i;
                s.RegisterSpace = desc.samplersSpaceIndex;
                s.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                samplers.push_back(s);
            }

            pipelines.resize(desc.pipelinesNum);
            for (uint32_t i = 0; i < desc.pipelinesNum; ++i)
            {
                const nrd::PipelineDesc& p = desc.pipelines[i];
                if (!p.computeShaderDXIL.bytecode || !p.computeShaderDXIL.size)
                {
                    log("NRD pipeline %u (%s) has no DXIL bytecode", i, p.shaderFileName ? p.shaderFileName : "?");
                    return false;
                }
                PipelineEntry& entry = pipelines[i];
                entry.hasConstantData = p.hasConstantData;
                entry.ranges.assign(p.resourceRanges, p.resourceRanges + p.resourceRangesNum);

                std::vector<D3D12_ROOT_PARAMETER> params;
                std::vector<D3D12_DESCRIPTOR_RANGE> d3dRanges(p.resourceRangesNum);
                if (p.hasConstantData)
                {
                    D3D12_ROOT_PARAMETER cbParam{};
                    cbParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
                    cbParam.Descriptor.ShaderRegister = desc.constantBufferRegisterIndex;
                    cbParam.Descriptor.RegisterSpace = desc.constantBufferSpaceIndex;
                    cbParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                    params.push_back(cbParam);
                }
                for (uint32_t r = 0; r < p.resourceRangesNum; ++r)
                {
                    d3dRanges[r].RangeType = (p.resourceRanges[r].descriptorType == nrd::DescriptorType::STORAGE_TEXTURE)
                        ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV
                        : D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
                    d3dRanges[r].NumDescriptors = p.resourceRanges[r].descriptorsNum;
                    d3dRanges[r].BaseShaderRegister = p.resourceRanges[r].baseRegisterIndex;
                    d3dRanges[r].RegisterSpace = desc.resourcesSpaceIndex;
                    d3dRanges[r].OffsetInDescriptorsFromTableStart = 0;

                    D3D12_ROOT_PARAMETER rp{};
                    rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                    rp.DescriptorTable.NumDescriptorRanges = 1;
                    rp.DescriptorTable.pDescriptorRanges = &d3dRanges[r];
                    rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                    params.push_back(rp);
                }

                D3D12_ROOT_SIGNATURE_DESC rsDesc{};
                rsDesc.NumParameters = UINT(params.size());
                rsDesc.pParameters = params.data();
                rsDesc.NumStaticSamplers = UINT(samplers.size());
                rsDesc.pStaticSamplers = samplers.data();

                ComPtr<ID3DBlob> sigBlob, errBlob;
                if (FAILED(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob)))
                {
                    log("NRD root signature serialize failed on pipeline %u", i);
                    return false;
                }
                if (FAILED(device->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(),
                    IID_PPV_ARGS(&entry.rootSig))))
                {
                    log("NRD CreateRootSignature failed on pipeline %u", i);
                    return false;
                }

                D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
                psoDesc.pRootSignature = entry.rootSig.Get();
                psoDesc.CS.pShaderBytecode = p.computeShaderDXIL.bytecode;
                psoDesc.CS.BytecodeLength = SIZE_T(p.computeShaderDXIL.size);
                if (FAILED(device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&entry.pso))))
                {
                    log("NRD CreateComputePipelineState failed on pipeline %u (%s)",
                        i, p.shaderFileName ? p.shaderFileName : "?");
                    return false;
                }
            }
            log("NRD created %u DXIL compute pipelines", desc.pipelinesNum);
            return true;
        }

        template <typename LogFn>
        bool CreateDescriptorAndCbHeaps(LogFn&& log)
        {
            D3D12_DESCRIPTOR_HEAP_DESC hd{};
            hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            hd.NumDescriptors = kDescsPerFrame * kRingSlots;
            hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&descHeap))))
            {
                log("NRD descriptor heap creation failed");
                return false;
            }
            descStride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_UPLOAD;
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            rd.Width = kCbBytesPerFrame * kRingSlots;
            rd.Height = 1;
            rd.DepthOrArraySize = 1;
            rd.MipLevels = 1;
            rd.SampleDesc.Count = 1;
            rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&cbBuffer))))
            {
                log("NRD upload CB buffer creation failed");
                return false;
            }
            D3D12_RANGE empty{ 0, 0 };
            if (FAILED(cbBuffer->Map(0, &empty, reinterpret_cast<void**>(&cbMapped))))
            {
                log("NRD upload CB map failed");
                return false;
            }
            return true;
        }

        bool CreateTex(UINT w, UINT h, DXGI_FORMAT fmt, TrackedTexture& out)
        {
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            rd.Width = (std::max)(1u, w);
            rd.Height = (std::max)(1u, h);
            rd.DepthOrArraySize = 1;
            rd.MipLevels = 1;
            rd.Format = fmt;
            rd.SampleDesc.Count = 1;
            rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            out.format = fmt;
            out.state = D3D12_RESOURCE_STATE_COMMON;
            return SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&out.resource)));
        }

        template <typename LogFn>
        bool ResizePools(UINT width, UINT height, LogFn&& log)
        {
            const nrd::InstanceDesc& desc = pGetInstanceDesc(*instance);
            permanentPool.clear();
            transientPool.clear();
            permanentPool.resize(desc.permanentPoolSize);
            transientPool.resize(desc.transientPoolSize);

            for (uint32_t i = 0; i < desc.permanentPoolSize; ++i)
            {
                const auto& td = desc.permanentPool[i];
                const UINT df = (std::max)(UINT(1u), UINT(td.downsampleFactor));
                if (!CreateTex((width + df - 1u) / df, (height + df - 1u) / df, ToDxgiFormat(td.format), permanentPool[i]))
                {
                    log("NRD permanent pool texture %u creation failed", i);
                    return false;
                }
            }
            for (uint32_t i = 0; i < desc.transientPoolSize; ++i)
            {
                const auto& td = desc.transientPool[i];
                const UINT df = (std::max)(UINT(1u), UINT(td.downsampleFactor));
                if (!CreateTex((width + df - 1u) / df, (height + df - 1u) / df, ToDxgiFormat(td.format), transientPool[i]))
                {
                    log("NRD transient pool texture %u creation failed", i);
                    return false;
                }
            }
            // PrepareNrd stores signed XYZ and linear roughness directly. FP16
            // preserves that encoding without requiring a SNORM UAV store.
            if (!CreateTex(width, height, DXGI_FORMAT_R16G16_FLOAT, inMv) ||
                !CreateTex(width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, inNormalRoughness) ||
                !CreateTex(width, height, DXGI_FORMAT_R32_FLOAT, inViewZ) ||
                !CreateTex(width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, inDiffRadHit) ||
                !CreateTex(width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, inSpecRadHit) ||
                !CreateTex(width, height, DXGI_FORMAT_R16_FLOAT, inPenumbra) ||
                !CreateTex(width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, outDiffRadHit) ||
                !CreateTex(width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, outSpecRadHit) ||
                !CreateTex(width, height, DXGI_FORMAT_R8_UNORM, outShadow))
            {
                log("NRD external I/O texture creation failed");
                return false;
            }
            poolWidth = width;
            poolHeight = height;
            log("NRD pools allocated for %ux%u (perm=%u, trans=%u)",
                width, height, desc.permanentPoolSize, desc.transientPoolSize);
            return true;
        }

        TrackedTexture* ResolveResource(const nrd::ResourceDesc& r)
        {
            switch (r.type)
            {
                case nrd::ResourceType::IN_MV:                    return &inMv;
                case nrd::ResourceType::IN_NORMAL_ROUGHNESS:      return &inNormalRoughness;
                case nrd::ResourceType::IN_VIEWZ:                 return &inViewZ;
                case nrd::ResourceType::IN_DIFF_RADIANCE_HITDIST: return &inDiffRadHit;
                case nrd::ResourceType::IN_SPEC_RADIANCE_HITDIST: return &inSpecRadHit;
                case nrd::ResourceType::IN_PENUMBRA:              return &inPenumbra;
                case nrd::ResourceType::OUT_DIFF_RADIANCE_HITDIST:return &outDiffRadHit;
                case nrd::ResourceType::OUT_SPEC_RADIANCE_HITDIST:return &outSpecRadHit;
                case nrd::ResourceType::OUT_SHADOW_TRANSLUCENCY:  return &outShadow;
                case nrd::ResourceType::PERMANENT_POOL:
                    return r.indexInPool < permanentPool.size() ? &permanentPool[r.indexInPool] : nullptr;
                case nrd::ResourceType::TRANSIENT_POOL:
                    return r.indexInPool < transientPool.size() ? &transientPool[r.indexInPool] : nullptr;
                default: return nullptr;
            }
        }

        // Factor our row-major WorldToClip / ClipToRelativeWorld into exact column-major
        // worldToViewMatrix + unjittered viewToClipMatrix for NRD.
        static void BuildNrdMatrices(
            const float worldToClip[4][4],
            const float clipToRelWorld[4][4],
            const float eye[3],
            float outWorldToViewCol[16],
            float outViewToClipCol[16])
        {
            auto mulClip = [&](float x, float y, float z, float w, float out[3]) {
                const float rw = clipToRelWorld[3][0] * x + clipToRelWorld[3][1] * y +
                                 clipToRelWorld[3][2] * z + clipToRelWorld[3][3] * w;
                const float invW = std::abs(rw) > 1e-7f ? (1.0f / rw) : 1.0f;
                for (int i = 0; i < 3; ++i)
                    out[i] = (clipToRelWorld[i][0] * x + clipToRelWorld[i][1] * y +
                              clipToRelWorld[i][2] * z + clipToRelWorld[i][3] * w) * invW;
            };
            auto norm3 = [](float v[3]) {
                const float len = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
                if (len > 1e-7f) { v[0] /= len; v[1] /= len; v[2] /= len; }
            };
            auto dot3 = [](const float a[3], const float b[3]) {
                return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
            };

            float pR[3], pL[3], pU[3], pD[3];
            mulClip( 1.0f, 0.0f, 0.5f, 1.0f, pR);
            mulClip(-1.0f, 0.0f, 0.5f, 1.0f, pL);
            mulClip( 0.0f, 1.0f, 0.5f, 1.0f, pU);
            mulClip( 0.0f,-1.0f, 0.5f, 1.0f, pD);

            float F[3] = { worldToClip[3][0], worldToClip[3][1], worldToClip[3][2] };
            norm3(F);
            float R[3] = { pR[0] - pL[0], pR[1] - pL[1], pR[2] - pL[2] };
            const float rf = dot3(R, F);
            for (int i = 0; i < 3; ++i) R[i] -= rf * F[i];
            norm3(R);
            float U[3] = { pU[0] - pD[0], pU[1] - pD[1], pU[2] - pD[2] };
            const float uf = dot3(U, F);
            const float ur = dot3(U, R);
            for (int i = 0; i < 3; ++i) U[i] -= uf * F[i] + ur * R[i];
            norm3(U);

            float w2v[4][4] = {
                { R[0], R[1], R[2], -dot3(R, eye) },
                { U[0], U[1], U[2], -dot3(U, eye) },
                { F[0], F[1], F[2], -dot3(F, eye) },
                { 0.0f, 0.0f, 0.0f, 1.0f }
            };
            float v2w[4][4] = {
                { R[0], U[0], F[0], eye[0] },
                { R[1], U[1], F[1], eye[1] },
                { R[2], U[2], F[2], eye[2] },
                { 0.0f, 0.0f, 0.0f, 1.0f }
            };
            float v2c[4][4]{};
            for (int r = 0; r < 4; ++r)
                for (int c = 0; c < 4; ++c)
                    for (int k = 0; k < 4; ++k)
                        v2c[r][c] += worldToClip[r][k] * v2w[k][c];

            // WorldToClip and its relative inverse already exclude jitter.
            // Convert row-major -> column-major for NRD.
            for (int col = 0; col < 4; ++col)
            {
                for (int row = 0; row < 4; ++row)
                {
                    outWorldToViewCol[col * 4 + row] = w2v[row][col];
                    outViewToClipCol[col * 4 + row] = v2c[row][col];
                }
            }
        }
    };
}
