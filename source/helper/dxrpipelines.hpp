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
#include <thread>
#include <unordered_map>

namespace DxrReflections
{
    // One driver call at a time. Only the helper's recording thread accesses
    // pending, logs results or installs PSOs. Jobs own their D3D dependencies.
    class PipelineCompiler
    {
        using Pipeline = Microsoft::WRL::ComPtr<ID3D12PipelineState>;
        struct Result
        {
            Pipeline pipeline;
            ULONGLONG milliseconds;
        };
        using Job = std::packaged_task<Result()>;
        std::unordered_map<const unsigned char*, std::future<Result>> pending;
        std::deque<Job> jobs;
        std::mutex mutex;
        std::condition_variable wake;
        bool stopping = false;
        std::thread worker;

        void Run()
        {
            for (;;)
            {
                Job job;
                {
                    std::unique_lock lock(mutex);
                    wake.wait(lock, [&] { return stopping || !jobs.empty(); });
                    if (stopping) return;
                    job = std::move(jobs.front());
                    jobs.pop_front();
                }
                job();
            }
        }

    public:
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
            D3D12_PIPELINE_STATE_FLAGS flags, void (*log)(const char*, ...),
            const char* stage, const unsigned char (&code)[N])
        {
            if (target) return true;
            auto it = pending.find(code);
            if (it == pending.end())
            {
                if (!worker.joinable()) worker = std::thread([this] { Run(); });
                Job job([dev = Microsoft::WRL::ComPtr<ID3D12Device5>(device),
                    signature = Microsoft::WRL::ComPtr<ID3D12RootSignature>(root),
                    bytes = &code[0], flags, stage]
                {
                    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
                    desc.pRootSignature = signature.Get();
                    desc.CS = { bytes, N };
                    desc.Flags = flags;
                    Result built{};
                    const auto start = GetTickCount64();
                    const auto hr = dev->CreateComputePipelineState(&desc, IID_PPV_ARGS(&built.pipeline));
                    built.milliseconds = GetTickCount64() - start;
                    if (FAILED(hr))
                    {
                        char message[160]{};
                        std::snprintf(message, sizeof(message), "DXR %s compute PSO failed (HRESULT 0x%08lX, device status 0x%08lX)",
                            stage, static_cast<unsigned long>(hr), static_cast<unsigned long>(dev->GetDeviceRemovedReason()));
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
            log("DXR pipeline %s ready in %llu ms (background)", stage, built.milliseconds);
            return true;
        }
    };
}
