#pragma once

#include <d3d12.h>
#include <wrl/client.h>
#include <chrono>
#include <cstddef>
#include <utility>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <future>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include "dxrpipelinecache.hpp"
#include "renderer/trace_startup.hpp"

namespace DxrReflections
{
    // One driver call at a time. Only the helper's recording thread accesses
    // pending or installs PSOs. Jobs own their D3D dependencies.
    class PipelineCompiler
    {
        using Pipeline = Microsoft::WRL::ComPtr<ID3D12PipelineState>;
        struct Result
        {
            Pipeline pipeline;
            ULONGLONG milliseconds;
            bool hit;
        };
        using Job = std::packaged_task<Result()>;
        std::unordered_map<const unsigned char*, std::future<Result>> pending;
        std::deque<Job> jobs;
        std::mutex mutex;
        std::condition_variable wake;
        bool stopping = false;
        PipelineCache cache;
        std::wstring cacheFolder = L"RenderScene";
        std::thread worker;

        void Run(ID3D12Device5* device)
        {
            for (;;)
            {
                Job job;
                {
                    std::unique_lock lock(mutex);
                    wake.wait(lock, [&] { return stopping || !jobs.empty(); });
                    if (stopping) break;
                    job = std::move(jobs.front());
                    jobs.pop_front();
                }
                job();
                // Batch bursts of related PSOs. Save while the helper is alive:
                // the game can close its job object without graceful shutdown.
                std::unique_lock lock(mutex);
                if (!wake.wait_for(lock, std::chrono::milliseconds(200), [&] { return stopping || !jobs.empty(); }))
                {
                    lock.unlock();
                    cache.Flush(device);
                }
            }
            cache.Flush(device);
        }

    public:
        void SetCacheFolder(const wchar_t* folder)
        {
            if (!worker.joinable() && folder && *folder) cacheFolder = folder;
        }

        ~PipelineCompiler()
        {
            {
                std::lock_guard lock(mutex);
                stopping = true;
                jobs.clear();
            }
            wake.notify_one();
            if (worker.joinable()) worker.join();
        }

        // Configure can replace the root signature while the driver is still
        // working. Discard its future without waiting or reusing its result.
        void Cancel()
        {
            pending.clear();
            std::lock_guard lock(mutex);
            jobs.clear();
        }

        template<size_t N>
        bool Poll(Pipeline& target, ID3D12Device5* device, ID3D12RootSignature* root,
            uint64_t adapter, uint64_t rootHash, D3D12_PIPELINE_STATE_FLAGS flags, void (*log)(const char*, ...),
            const char* stage, const unsigned char (&code)[N], RenderScene::TraceStartup* trace)
        {
            if (target) return true;
            auto it = pending.find(code);
            if (it == pending.end())
            {
                Microsoft::WRL::ComPtr<ID3D12Device5> dev(device);
                if (!worker.joinable())
                    worker = std::thread([this, dev, adapter, log]
                    {
                        cache.Open(dev.Get(), adapter, log, cacheFolder.c_str());
                        Run(dev.Get());
                    });
                Job job([this, dev, rootHash,
                    signature = Microsoft::WRL::ComPtr<ID3D12RootSignature>(root),
                    bytes = &code[0], flags, stage, log, trace]
                {
                    // Finish queued futures without asking a removed device
                    // to compile more shaders, even if the host stopped polling.
                    const auto status = dev->GetDeviceRemovedReason();
                    if (FAILED(status))
                    {
                        log("DXR skipping %s on removed device (0x%08lX)", stage, static_cast<unsigned long>(status));
                        throw std::runtime_error("DXR pipeline skipped after device loss");
                    }
                    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
                    desc.pRootSignature = signature.Get();
                    desc.CS = { bytes, N };
                    desc.Flags = flags;
                    Result built{};
                    const auto start = GetTickCount64();
                    log("DXR driver begin %s (%zu bytes)", stage, N);
                    HRESULT hr;
                    {
                        RenderScene::TraceBuildScope building(trace);
                        hr = cache.Create(dev.Get(), desc, rootHash, stage, built.pipeline.GetAddressOf(), built.hit);
                    }
                    built.milliseconds = GetTickCount64() - start;
                    log("DXR driver end %s in %llu ms (0x%08lX)", stage, built.milliseconds, static_cast<unsigned long>(hr));
                    if (FAILED(hr))
                    {
                        char message[160]{};
                        std::snprintf(message, sizeof(message), "DXR %s compute PSO failed (HRESULT 0x%08lX, device status 0x%08lX)",
                            stage, static_cast<unsigned long>(hr), static_cast<unsigned long>(dev->GetDeviceRemovedReason()));
                        log("%s", message);
                        throw std::runtime_error(message);
                    }
                    return built;
                });
                pending.emplace(code, job.get_future());
                {
                    std::lock_guard lock(mutex);
                    jobs.push_back(std::move(job));
                }
                wake.notify_one();
                log("Queued DXR pipeline %s", stage);
                return false;
            }
            if (it->second.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return false;
            auto result = std::move(it->second);
            pending.erase(it);
            auto built = result.get();
            target = std::move(built.pipeline);
            // Preserve stable dispatch names in vendor captures on cache hits too.
            const std::wstring name(stage,stage+std::char_traits<char>::length(stage));
            target->SetName(name.c_str());
            log("DXR pipeline %s ready in %llu ms (background, %s)", stage, built.milliseconds,
                built.hit ? "library hit" : "compiled");
            return true;
        }
    };
}
