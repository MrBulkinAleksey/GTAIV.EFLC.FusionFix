#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <ffx_api.h>
#include <ffx_api_loader.h>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

namespace RenderScene::DX12
{
    // One runtime per SDK owner. Drop all contexts before closing the loader.
    class FidelityFxRuntime
    {
        HMODULE module = nullptr;
        HMODULE upscale = nullptr;
        HMODULE generation = nullptr;
        std::filesystem::path providerDirectory;

        static HMODULE Load(const std::filesystem::path& path)
        {
            return LoadLibraryExW(path.c_str(), nullptr,
                LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        }

    public:
        ffxFunctions api{};

        FidelityFxRuntime() = default;
        FidelityFxRuntime(const FidelityFxRuntime&) = delete;
        FidelityFxRuntime& operator=(const FidelityFxRuntime&) = delete;
        ~FidelityFxRuntime() { Close(); }

        void Close()
        {
            api = {};
            if (module) FreeLibrary(module);
            if (generation) FreeLibrary(generation);
            if (upscale) FreeLibrary(upscale);
            module = generation = upscale = nullptr;
            providerDirectory.clear();
        }

        // SDK 2.x loads separate providers by name. When embedded, keep
        // explicit references to the adjacent libraries instead of changing
        // the host's DLL search path. SDK 1.1 ships a single library.
        void LoadAdjacentProviders()
        {
            if (providerDirectory.empty()) return;
            if (!upscale) upscale = Load(providerDirectory / L"amd_fidelityfx_upscaler_dx12.dll");
            if (!generation && api.Configure)
                generation = Load(providerDirectory / L"amd_fidelityfx_framegeneration_dx12.dll");
        }

        const std::filesystem::path& ProviderDirectory() const { return providerDirectory; }

        bool Open(const std::vector<std::wstring>& searchPaths, void (*log)(const char*, ...) = nullptr)
        {
            Close();
            for (const auto& dir : searchPaths)
            {
                if (dir.empty()) continue;
                std::error_code error;
                const auto folder = std::filesystem::absolute(dir, error);
                if (error || !folder.is_absolute()) continue;
                for (bool split : { true, false })
                {
                    const auto path = folder / (split ? L"amd_fidelityfx_loader_dx12.dll" : L"amd_fidelityfx_dx12.dll");
                    module = Load(path);
                    if (!module) continue;
                    ffxLoadFunctions(&api, module);
                    if (!api.CreateContext || !api.DestroyContext || !api.Query || !api.Dispatch)
                    {
                        if (log) log("Ignoring incomplete FidelityFX runtime: %ls", path.c_str());
                        Close();
                        continue;
                    }
                    if (split) providerDirectory = folder;
                    if (log) log("FidelityFX runtime: %ls", path.c_str());
                    return true;
                }
            }
            return false;
        }
    };
}
