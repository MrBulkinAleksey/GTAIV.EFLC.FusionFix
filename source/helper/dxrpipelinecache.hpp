#pragma once

#include <d3d12.h>
#include <shlobj.h>
#include <wrl/client.h>
#include <cstdint>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace DxrReflections
{
    // One library per helper device. Only the pipeline worker accesses it.
    class PipelineCache
    {
        using Logger = void (*)(const char*, ...);
        static constexpr size_t MaxBytes = 64u << 20;
        struct Header
        {
            uint64_t magic, checksum;
        };
        static constexpr uint64_t Magic = 0x0142494c52584446ull; // FDXRLIB, version 1

        Logger log = nullptr;
        std::filesystem::path path;
        // CreatePipelineLibrary borrows the bytes. Release the COM object first.
        std::vector<unsigned char> backing;
        Microsoft::WRL::ComPtr<ID3D12PipelineLibrary> library;
        bool dirty = false;

        bool Read()
        {
            std::ifstream file(path, std::ios::binary | std::ios::ate);
            if (!file) return false;
            const auto length = static_cast<std::streamoff>(file.tellg());
            if (length <= std::streamoff(sizeof(Header)) || length > std::streamoff(MaxBytes + sizeof(Header))) return false;
            Header header{};
            file.seekg(0);
            if (!file.read(reinterpret_cast<char*>(&header), sizeof(header)) || header.magic != Magic) return false;
            backing.resize(size_t(length) - sizeof(header));
            return file.read(reinterpret_cast<char*>(backing.data()), backing.size()) &&
                header.checksum == Hash(backing.data(), backing.size());
        }

        bool Write()
        {
            const size_t size = library->GetSerializedSize();
            if (!size || size > MaxBytes)
            {
                log("DXR library serialization skipped (%zu bytes)", size);
                return false;
            }
            std::vector<unsigned char> bytes(size);
            if (FAILED(library->Serialize(bytes.data(), size))) return false;
            const Header header{ Magic, Hash(bytes.data(), size) };
            auto temporary = path;
            temporary += L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
            std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
            if (!file) return false;
            file.write(reinterpret_cast<const char*>(&header), sizeof(header));
            file.write(reinterpret_cast<const char*>(bytes.data()), size);
            file.close();
            if (!file || !MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
            {
                DeleteFileW(temporary.c_str());
                return false;
            }
            log("DXR library saved (%zu bytes)", size);
            return true;
        }

    public:
        static uint64_t Hash(const void* bytes, size_t size)
        {
            uint64_t seed = 14695981039346656037ull;
            const auto* data = static_cast<const unsigned char*>(bytes);
            for (size_t i = 0; i < size; ++i) seed = (seed ^ data[i]) * 1099511628211ull;
            return seed;
        }

        void Open(ID3D12Device5* device, uint64_t adapter, Logger logger, const wchar_t* cacheFolder) noexcept
        {
            log = logger;
            D3D12_FEATURE_DATA_SHADER_CACHE support{};
            if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_CACHE, &support, sizeof(support))) ||
                !(support.SupportFlags & D3D12_SHADER_CACHE_SUPPORT_LIBRARY))
            {
                log("DXR pipeline libraries unsupported, using regular compilation");
                return;
            }
            try
            {
                wchar_t folder[MAX_PATH]{}, name[64]{};
                if (FAILED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, folder)))
                {
                    log("DXR cache folder unavailable");
                    return;
                }
                std::swprintf(name, 64, L"dxr-%016llx.bin", adapter);
                path = std::filesystem::path(folder) / cacheFolder / name;
                std::filesystem::create_directories(path.parent_path());
                if (Read())
                {
                    const auto hr = device->CreatePipelineLibrary(backing.data(), backing.size(), IID_PPV_ARGS(&library));
                    if (SUCCEEDED(hr))
                    {
                        log("DXR library loaded from %ls (%zu bytes)", path.c_str(), backing.size());
                        return;
                    }
                    log("DXR library rejected by driver (0x%08lX), rebuilding", static_cast<unsigned long>(hr));
                }
                std::vector<unsigned char>().swap(backing);
                const auto hr = device->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&library));
                if (FAILED(hr)) log("DXR library unavailable (0x%08lX)", static_cast<unsigned long>(hr));
                else log("DXR library starting empty at %ls", path.c_str());
            }
            catch (...)
            {
                std::vector<unsigned char>().swap(backing);
                log("DXR library could not be opened, using regular compilation");
            }
        }

        HRESULT Create(ID3D12Device5* device, const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc,
            uint64_t rootHash, const char* stage, ID3D12PipelineState** result, bool& hit)
        {
            wchar_t key[64]{};
            if (library)
            {
                const auto shader = Hash(desc.CS.pShaderBytecode, desc.CS.BytecodeLength);
                std::swprintf(key, 64, L"%016llx-%016llx-%08x", rootHash, shader, unsigned(desc.Flags));
                log("DXR PSO %s LoadComputePipeline key %ls", stage, key);
                const auto loaded = library->LoadComputePipeline(key, &desc, IID_PPV_ARGS(result));
                if (SUCCEEDED(loaded))
                {
                    hit = true;
                    return S_OK;
                }
                // A failed library load can also be the first report of device loss.
                if (FAILED(device->GetDeviceRemovedReason())) return loaded;
                log("DXR PSO %s CreateComputePipelineState after library result 0x%08lX", stage, static_cast<unsigned long>(loaded));
            }
            else log("DXR PSO %s CreateComputePipelineState without library", stage);
            const auto hr = device->CreateComputePipelineState(&desc, IID_PPV_ARGS(result));
            if (SUCCEEDED(hr) && library)
            {
                log("DXR PSO %s StorePipeline", stage);
                const auto stored = library->StorePipeline(key, *result);
                if (SUCCEEDED(stored)) dirty = true;
                else log("DXR library store failed (0x%08lX)", static_cast<unsigned long>(stored));
            }
            return hr;
        }

        void Flush(ID3D12Device5* device) noexcept
        {
            if (!dirty) return;
            dirty = false;
            if (FAILED(device->GetDeviceRemovedReason())) return;
            try { if (Write()) return; }
            catch (...) {}
            log("DXR library save failed, keeping previous file");
        }
    };
}
