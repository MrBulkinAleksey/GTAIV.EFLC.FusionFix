#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>
#include <cstdint>
#include <string>
#include <vector>

#include "NrProxyExposure.h"
#include "NrProxyEncode.h"
#include "NrProxyDecode.h"

namespace RenderScene::DX12
{
    using DlssNrLog = void (*)(const char*, ...);

    struct DlssNrControls
    {
        float intensity = 0.85f;
        int32_t style = 0;
        float localStructure = 1.0f;
        float localTone = 1.0f;
        float skinStructure = 0.35f;
        bool useAutoMask = true;
        uint32_t passes = 1;
    };

    // Optional D3D12 wrapper for DLSSNR-AMD (nvngx.dll_dlssnr.dll).
    // Loads dynamically if present beside the helper or in the game/plugins directories;
    // bridges scene-referred linear HDR outputs to display-referred sRGB proxy buffers
    // with smoothed auto-exposure and hue-preserving Reinhard, leaving the caller's
    // resource states unchanged across Evaluate().
    class DlssNrRuntime
    {
        using PfnCreate = void* (*)(const wchar_t* snippetPath, const wchar_t* dataPath,
            ID3D12Device* device, ID3D12GraphicsCommandList* cmd, void* capabilityParams,
            unsigned int width, unsigned int height, int preset, float intensity, int style,
            float localStructure, float localTone, float skinStructure, int useAutoMask,
            int uiCorrection);
        using PfnEvaluateV2 = int (*)(ID3D12GraphicsCommandList* cmd, void* feature,
            void* capabilityParams, ID3D12Resource* color, ID3D12Resource* depth,
            ID3D12Resource* motion, ID3D12Resource* output, unsigned int width,
            unsigned int height, unsigned int guideWidth, unsigned int guideHeight,
            unsigned int motionWidth, unsigned int motionHeight, unsigned int depthBaseX,
            unsigned int depthBaseY, unsigned int motionBaseX, unsigned int motionBaseY,
            int depthInverted, int reset, float intensity, int style, float localStructure,
            float localTone, float skinStructure, int useAutoMask, float mvScaleX, float mvScaleY);
        using PfnRelease = void (*)(void* feature);
        using PfnError = const char* (*)();

        static constexpr int kNgxResultSuccess = 1;
        static constexpr uint32_t kMaxPasses = 4;

        HMODULE module = nullptr;
        PfnCreate fnCreate = nullptr;
        PfnEvaluateV2 fnEvaluateV2 = nullptr;
        PfnRelease fnRelease = nullptr;
        PfnError fnError = nullptr;

        ID3D12Device* device = nullptr;
        void* features[kMaxPasses]{};
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t lastPasses = 0;
        bool failed = false;
        bool exposureReset = true;

        Microsoft::WRL::ComPtr<ID3D12RootSignature> proxyRoot;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> exposurePso;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> encodePso;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> decodePso;
        Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
        UINT descriptorStride = 0;
        Microsoft::WRL::ComPtr<ID3D12Resource> proxyInput;
        Microsoft::WRL::ComPtr<ID3D12Resource> proxyOutput;
        Microsoft::WRL::ComPtr<ID3D12Resource> exposureBuf;

        static void Transition(ID3D12GraphicsCommandList* cmd, ID3D12Resource* res,
            D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
        {
            if (before == after) return;
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = res;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = before;
            b.Transition.StateAfter = after;
            cmd->ResourceBarrier(1, &b);
        }

        static void UavBarrier(ID3D12GraphicsCommandList* cmd, ID3D12Resource* res)
        {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            b.UAV.pResource = res;
            cmd->ResourceBarrier(1, &b);
        }

        bool EnsurePipeline(ID3D12Device* d3d)
        {
            if (proxyRoot && exposurePso && encodePso && decodePso && heap && exposureBuf) return true;

            D3D12_DESCRIPTOR_RANGE ranges[2]{};
            ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            ranges[0].NumDescriptors = 1;
            ranges[0].BaseShaderRegister = 0;
            ranges[0].OffsetInDescriptorsFromTableStart = 0;
            ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            ranges[1].NumDescriptors = 2;
            ranges[1].BaseShaderRegister = 0;
            ranges[1].OffsetInDescriptorsFromTableStart = 1;

            D3D12_ROOT_PARAMETER params[2]{};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            params[0].Constants.ShaderRegister = 0;
            params[0].Constants.Num32BitValues = 3;
            params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[1].DescriptorTable.NumDescriptorRanges = 2;
            params[1].DescriptorTable.pDescriptorRanges = ranges;
            params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

            D3D12_ROOT_SIGNATURE_DESC rsDesc{};
            rsDesc.NumParameters = 2;
            rsDesc.pParameters = params;

            Microsoft::WRL::ComPtr<ID3DBlob> sig, err;
            if (FAILED(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)) ||
                FAILED(d3d->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&proxyRoot))))
                return false;

            auto makePso = [&](const void* bytecode, SIZE_T size, Microsoft::WRL::ComPtr<ID3D12PipelineState>& out) -> bool
            {
                D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
                desc.pRootSignature = proxyRoot.Get();
                desc.CS = { bytecode, size };
                return SUCCEEDED(d3d->CreateComputePipelineState(&desc, IID_PPV_ARGS(&out)));
            };
            if (!makePso(NrProxyExposureShader, sizeof(NrProxyExposureShader), exposurePso) ||
                !makePso(NrProxyEncodeShader, sizeof(NrProxyEncodeShader), encodePso) ||
                !makePso(NrProxyDecodeShader, sizeof(NrProxyDecodeShader), decodePso))
                return false;

            D3D12_RESOURCE_DESC bufDesc{};
            bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bufDesc.Width = sizeof(float);
            bufDesc.Height = 1;
            bufDesc.DepthOrArraySize = 1;
            bufDesc.MipLevels = 1;
            bufDesc.SampleDesc.Count = 1;
            bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            bufDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            D3D12_HEAP_PROPERTIES props{};
            props.Type = D3D12_HEAP_TYPE_DEFAULT;
            if (FAILED(d3d->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &bufDesc,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&exposureBuf))))
                return false;

            D3D12_DESCRIPTOR_HEAP_DESC hd{};
            hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            hd.NumDescriptors = 9;
            hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            if (FAILED(d3d->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap))))
                return false;
            descriptorStride = d3d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            return true;
        }

        void BindProxy(ID3D12GraphicsCommandList* cmd, ID3D12PipelineState* pso, UINT descriptorOffset, bool resetExposure)
        {
            ID3D12DescriptorHeap* heaps[] = { heap.Get() };
            cmd->SetDescriptorHeaps(1, heaps);
            cmd->SetComputeRootSignature(proxyRoot.Get());
            cmd->SetPipelineState(pso);
            const UINT constants[3] = { width, height, resetExposure ? 1u : 0u };
            cmd->SetComputeRoot32BitConstants(0, 3, constants, 0);
            auto gpu = heap->GetGPUDescriptorHandleForHeapStart();
            gpu.ptr += SIZE_T(descriptorOffset) * descriptorStride;
            cmd->SetComputeRootDescriptorTable(1, gpu);
        }

        static std::wstring JoinPath(const std::wstring& dir, const wchar_t* file)
        {
            if (dir.empty()) return {};
            std::wstring out = dir;
            if (out.back() != L'\\' && out.back() != L'/') out.push_back(L'\\');
            out += file;
            return out;
        }

        static void SyncRdna3LinuxModels(const std::wstring& dir)
        {
            const std::wstring srcDir = JoinPath(dir, L"dlssnr-amd");
            const std::wstring dstDir = JoinPath(dir, L"dlssnr-amd\\rdna3-linux\\dlssnr-amd");
            if (GetFileAttributesW(dstDir.c_str()) == INVALID_FILE_ATTRIBUTES)
                CreateDirectoryW(dstDir.c_str(), nullptr);
            // Map both modern (0.0.7+) and legacy (0.0.6) model filenames into rdna3-linux.
            struct Mapping { const wchar_t* srcName; const wchar_t* dstName; };
            constexpr Mapping kMap[] = {
                { L"CC_SMALL_FP8.bin",       L"dlssnr-small.bin" },
                { L"CC_SMALL_FP8.bin",       L"CC_SMALL_FP8.bin" },
                { L"dlssnr-small.bin",       L"dlssnr-small.bin" },
                { L"CC_SILVER_AARDWOLD.bin", L"dlssnr.bin" },
                { L"CC_SILVER_AARDWOLD.bin", L"CC_SILVER_AARDWOLD.bin" },
                { L"dlssnr.bin",             L"dlssnr.bin" },
            };
            for (const auto& m : kMap)
            {
                const std::wstring src = JoinPath(srcDir, m.srcName);
                const std::wstring dst = JoinPath(dstDir, m.dstName);
                if (GetFileAttributesW(src.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
                if (GetFileAttributesW(dst.c_str()) != INVALID_FILE_ATTRIBUTES) continue;
                if (!CreateHardLinkW(dst.c_str(), src.c_str(), nullptr))
                    CopyFileW(src.c_str(), dst.c_str(), TRUE);
            }
        }

        bool TryLoad(const std::wstring& full, const char* label, std::string& message)
        {
            if (full.empty() || GetFileAttributesW(full.c_str()) == INVALID_FILE_ATTRIBUTES)
                return false;
            HMODULE lib = LoadLibraryExW(full.c_str(), nullptr,
                LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
            if (!lib) return false;

            auto c = reinterpret_cast<PfnCreate>(GetProcAddress(lib, "dlssnr_call_create"));
            auto e = reinterpret_cast<PfnEvaluateV2>(GetProcAddress(lib, "dlssnr_call_evaluate_v2"));
            auto r = reinterpret_cast<PfnRelease>(GetProcAddress(lib, "dlssnr_call_release"));
            auto err = reinterpret_cast<PfnError>(GetProcAddress(lib, "dlssnr_call_error"));
            if (!c || !e || !r)
            {
                FreeLibrary(lib);
                return false;
            }
            module = lib;
            fnCreate = c;
            fnEvaluateV2 = e;
            fnRelease = r;
            fnError = err;
            message = label;
            return true;
        }

    public:
        DlssNrRuntime() = default;
        DlssNrRuntime(const DlssNrRuntime&) = delete;
        DlssNrRuntime& operator=(const DlssNrRuntime&) = delete;
        ~DlssNrRuntime() { Shutdown(); }

        bool Available() const { return module && fnCreate && fnEvaluateV2 && fnRelease; }
        bool Ready() const { return Available() && features[0] && proxyInput && proxyOutput && !failed; }

        bool Init(const std::vector<std::wstring>& searchPaths, std::string& message, bool preferRdna3Linux = false)
        {
            Shutdown();
            std::vector<std::wstring> dirs;
            wchar_t self[MAX_PATH]{};
            if (const DWORD n = GetModuleFileNameW(nullptr, self, MAX_PATH); n && n < MAX_PATH)
            {
                if (wchar_t* slash = wcsrchr(self, L'\\'))
                {
                    *slash = L'\0';
                    dirs.emplace_back(self);
                }
            }
            for (const auto& d : searchPaths)
                if (!d.empty()) dirs.push_back(d);

            if (preferRdna3Linux)
            {
                for (const auto& dir : dirs)
                {
                    const std::wstring rdna3Dll = JoinPath(dir, L"dlssnr-amd\\rdna3-linux\\nvngx.dll_dlssnr.dll");
                    if (GetFileAttributesW(rdna3Dll.c_str()) != INVALID_FILE_ATTRIBUTES)
                    {
                        SyncRdna3LinuxModels(dir);
                        if (TryLoad(rdna3Dll, "DLSSNR-AMD available (RDNA3 Linux SPIR-V)", message))
                            return true;
                    }
                }
            }

            for (const auto& dir : dirs)
            {
                if (TryLoad(JoinPath(dir, L"nvngx.dll_dlssnr.dll"), "DLSSNR-AMD available (nvngx.dll_dlssnr.dll)", message))
                    return true;
            }
            message = "DLSSNR-AMD not found (optional nvngx.dll_dlssnr.dll absent)";
            return false;
        }

        bool Create(ID3D12Device* d3d, ID3D12GraphicsCommandList* cmd, ID3D12Resource* outputTex,
            uint32_t outW, uint32_t outH, const DlssNrControls& controls = {}, DlssNrLog log = nullptr)
        {
            Release();
            if (!Available() || !d3d || !cmd || !outputTex || !outW || !outH) return false;
            if (!EnsurePipeline(d3d))
            {
                if (log) log("DLSSNR-AMD proxy pipeline creation failed");
                return false;
            }

            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            desc.Width = outW;
            desc.Height = outH;
            desc.DepthOrArraySize = 1;
            desc.MipLevels = 1;
            desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            desc.SampleDesc.Count = 1;
            desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

            D3D12_HEAP_PROPERTIES props{};
            props.Type = D3D12_HEAP_TYPE_DEFAULT;
            if (FAILED(d3d->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc,
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&proxyInput))) ||
                FAILED(d3d->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&proxyOutput))))
            {
                Release();
                if (log) log("DLSSNR-AMD proxy texture allocation failed at %ux%u", outW, outH);
                return false;
            }

            // Static descriptor tables:
            // [0] outputTex SRV, [1] proxyInput UAV, [2] exposureBuf UAV (Exposure + Encode)
            // [3] proxyOutput SRV, [4] outputTex UAV, [5] exposureBuf UAV (Decode odd passes)
            // [6] proxyInput SRV, [7] outputTex UAV, [8] exposureBuf UAV (Decode even passes)
            auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
            D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
            srv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srv.Texture2D.MipLevels = 1;

            D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
            uav.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;

            D3D12_UNORDERED_ACCESS_VIEW_DESC expUav{};
            expUav.Format = DXGI_FORMAT_UNKNOWN;
            expUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            expUav.Buffer.NumElements = 1;
            expUav.Buffer.StructureByteStride = sizeof(float);

            d3d->CreateShaderResourceView(outputTex, &srv, cpu);
            cpu.ptr += descriptorStride;
            d3d->CreateUnorderedAccessView(proxyInput.Get(), nullptr, &uav, cpu);
            cpu.ptr += descriptorStride;
            d3d->CreateUnorderedAccessView(exposureBuf.Get(), nullptr, &expUav, cpu);
            cpu.ptr += descriptorStride;
            d3d->CreateShaderResourceView(proxyOutput.Get(), &srv, cpu);
            cpu.ptr += descriptorStride;
            d3d->CreateUnorderedAccessView(outputTex, nullptr, &uav, cpu);
            cpu.ptr += descriptorStride;
            d3d->CreateUnorderedAccessView(exposureBuf.Get(), nullptr, &expUav, cpu);
            cpu.ptr += descriptorStride;
            d3d->CreateShaderResourceView(proxyInput.Get(), &srv, cpu);
            cpu.ptr += descriptorStride;
            d3d->CreateUnorderedAccessView(outputTex, nullptr, &uav, cpu);
            cpu.ptr += descriptorStride;
            d3d->CreateUnorderedAccessView(exposureBuf.Get(), nullptr, &expUav, cpu);

            device = d3d;
            features[0] = fnCreate(nullptr, nullptr, d3d, cmd, nullptr,
                outW, outH, 0 /* preset */, controls.intensity, controls.style,
                controls.localStructure, controls.localTone, controls.skinStructure,
                controls.useAutoMask ? 1 : 0, 0 /* uiCorrection */);
            if (!features[0])
            {
                const char* err = fnError ? fnError() : nullptr;
                if (log) log("DLSSNR-AMD feature creation failed at %ux%u: %s", outW, outH, err && *err ? err : "unknown error");
                Release();
                return false;
            }
            width = outW;
            height = outH;
            lastPasses = 0;
            failed = false;
            exposureReset = true;
            if (log) log("DLSSNR-AMD ready at %ux%u", outW, outH);
            return true;
        }

        // Expects outputTex in UNORDERED_ACCESS, depthTex and motionTex in NON_PIXEL_SHADER_RESOURCE.
        // Restores all three to their entry states before returning.
        bool Evaluate(ID3D12GraphicsCommandList* cmd, ID3D12Resource* outputTex,
            ID3D12Resource* depthTex, ID3D12Resource* motionTex,
            uint32_t renderW, uint32_t renderH, float mvScaleX, float mvScaleY,
            bool reset, const DlssNrControls& controls = {}, DlssNrLog log = nullptr)
        {
            if (!Ready() || !cmd || !outputTex || !renderW || !renderH) return false;
            if (controls.intensity <= 0.0f) return true;
            const uint32_t targetPasses = controls.passes < 1u ? 1u : (controls.passes > kMaxPasses ? kMaxPasses : controls.passes);

            // 1. Update smoothed auto-exposure and encode linear HDR outputTex -> sRGB proxyInput
            Transition(cmd, outputTex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            Transition(cmd, proxyInput.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            const bool resetExp = reset || exposureReset;
            exposureReset = false;
            BindProxy(cmd, exposurePso.Get(), 0, resetExp);
            cmd->Dispatch(1, 1, 1);
            UavBarrier(cmd, exposureBuf.Get());
            BindProxy(cmd, encodePso.Get(), 0, false);
            cmd->Dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1);
            Transition(cmd, proxyInput.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

            // 2. Run 1..kMaxPasses of DLSSNR-AMD ping-ponging between proxyInput and proxyOutput
            uint32_t completedPasses = 0;
            bool inputIsSrv = true; // invariant: proxyInput == SRV, proxyOutput == UAV
            for (uint32_t p = 0; p < targetPasses; ++p)
            {
                if (!features[p])
                {
                    features[p] = fnCreate(nullptr, nullptr, device, cmd, nullptr,
                        width, height, 0 /* preset */, controls.intensity, controls.style,
                        controls.localStructure, controls.localTone, controls.skinStructure,
                        controls.useAutoMask ? 1 : 0, 0 /* uiCorrection */);
                    if (!features[p])
                    {
                        const char* err = fnError ? fnError() : nullptr;
                        if (log) log("DLSSNR-AMD pass %u creation failed: %s", p + 1, err && *err ? err : "unknown error");
                        break;
                    }
                }
                if (p > 0)
                {
                    if (inputIsSrv)
                    {
                        Transition(cmd, proxyOutput.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                        Transition(cmd, proxyInput.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                        inputIsSrv = false;
                    }
                    else
                    {
                        Transition(cmd, proxyInput.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                        Transition(cmd, proxyOutput.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                        inputIsSrv = true;
                    }
                }

                ID3D12Resource* passSrc = inputIsSrv ? proxyInput.Get() : proxyOutput.Get();
                ID3D12Resource* passDst = inputIsSrv ? proxyOutput.Get() : proxyInput.Get();
                const bool passReset = reset || (p >= lastPasses);
                const int rc = fnEvaluateV2(
                    cmd, features[p], nullptr,
                    passSrc, depthTex, motionTex, passDst,
                    width, height,
                    renderW, renderH,
                    renderW, renderH,
                    0, 0, 0, 0,
                    0 /* depthInverted: standard [0, 1] depth */,
                    passReset ? 1 : 0,
                    controls.intensity, controls.style,
                    controls.localStructure, controls.localTone, controls.skinStructure,
                    controls.useAutoMask ? 1 : 0,
                    mvScaleX, mvScaleY);
                if (rc != kNgxResultSuccess)
                {
                    const char* err = fnError ? fnError() : nullptr;
                    if (log) log("DLSSNR-AMD pass %u evaluate failed (0x%08X): %s%s",
                        p + 1, static_cast<uint32_t>(rc), err && *err ? err : "unknown error",
                        p == 0 ? "; disabling until next Configure" : "");
                    if (p == 0) failed = true;
                    break;
                }
                completedPasses = p + 1;
            }
            lastPasses = completedPasses;

            // 3. Decode the last completed pass back to linear HDR outputTex and restore states
            //    (outputTex = UAV, proxyInput = SRV, proxyOutput = UAV)
            if (completedPasses > 0)
            {
                if (completedPasses % 2u == 1u)
                {
                    // Last pass wrote proxyOutput (UAV); proxyInput is SRV.
                    if (!inputIsSrv)
                    {
                        // Pass p+1 transitioned before failing; restore to proxyOutput=UAV, proxyInput=SRV.
                        Transition(cmd, proxyInput.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                        Transition(cmd, proxyOutput.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    }
                    Transition(cmd, proxyOutput.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    Transition(cmd, outputTex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    BindProxy(cmd, decodePso.Get(), 3, false);
                    cmd->Dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1);
                    Transition(cmd, proxyOutput.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                }
                else
                {
                    // Last pass wrote proxyInput (UAV); proxyOutput is SRV.
                    if (inputIsSrv)
                    {
                        // Pass p+1 transitioned before failing; proxyInput is already SRV and proxyOutput is UAV.
                        Transition(cmd, outputTex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                        BindProxy(cmd, decodePso.Get(), 6, false);
                        cmd->Dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1);
                    }
                    else
                    {
                        Transition(cmd, proxyInput.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                        Transition(cmd, outputTex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                        BindProxy(cmd, decodePso.Get(), 6, false);
                        cmd->Dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1);
                        Transition(cmd, proxyOutput.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    }
                }
                return true;
            }

            // Pass 0 failed: restore outputTex to UNORDERED_ACCESS intact.
            Transition(cmd, outputTex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            return false;
        }

        void Release()
        {
            for (auto& f : features)
            {
                if (f && fnRelease) fnRelease(f);
                f = nullptr;
            }
            device = nullptr;
            proxyInput.Reset();
            proxyOutput.Reset();
            width = height = lastPasses = 0;
            failed = false;
            exposureReset = true;
        }

        void Shutdown()
        {
            Release();
            heap.Reset();
            exposureBuf.Reset();
            exposurePso.Reset();
            encodePso.Reset();
            decodePso.Reset();
            proxyRoot.Reset();
            descriptorStride = 0;
            if (module) FreeLibrary(module);
            module = nullptr;
            fnCreate = nullptr;
            fnEvaluateV2 = nullptr;
            fnRelease = nullptr;
            fnError = nullptr;
        }
    };
}
