// GTAIV.EFLC.FusionFix.exe
//
// 64-bit helper of the plugin: NVIDIA DLSS (NGX) and AMD FSR only exist for 64-bit processes. It runs on
// its own D3D12 device, on the adapter the game renders with, and exchanges the frames with the game
// through shared textures and a shared fence. See upscaler_protocol.hpp for the protocol.
//
// This software contains source code provided by NVIDIA Corporation.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <cstdlib>
#include <cwchar>
#include <shellapi.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <unordered_set>
#include <string>
#include <vector>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_helpers.h>

#include <ffx_api.h>
#include <ffx_api_loader.h>
#include <ffx_upscale.h>
#include <ffx_framegeneration.h>
#include <dx12/ffx_api_dx12.h>
#include <dx12/ffx_api_framegeneration_dx12.h>

#include "upscaler_protocol.hpp"
#include "PrepareInputs.h"
#include "SpatialFallback.h"
#include "gtaivscene.hpp"
#include "scenerecorder.hpp"
#include "renderer/materials.hpp"
#include "renderer/view.hpp"
#include "materialstudy.hpp"
#include "effectstudy.hpp"
#include "lightingstudy.hpp"
#include "transmissionstudy.hpp"
#include "sceneimport.hpp"
#include "renderer_dx12.hpp"
#include "camera_stability.hpp"

using Microsoft::WRL::ComPtr;
namespace Protocol = UpscalerProtocol;

namespace
{
    // -----------------------------------------------------------------------------------------------
    // Log

    FILE* gLog = nullptr;
    std::mutex logMutex;

    void Log(const char* format, ...)
    {
        std::lock_guard lock(logMutex);
        if (!gLog)
            return;

        SYSTEMTIME time;
        GetLocalTime(&time);
        // The format of FusionFix's own logs (FusionLog.hpp): "[hh:mm:ss.mmm] [Feature.Component] text".
        fprintf(gLog, "[%02d:%02d:%02d.%03d] [UpscalerHelper] ", time.wHour, time.wMinute, time.wSecond, time.wMilliseconds);

        va_list args;
        va_start(args, format);
        vfprintf(gLog, format, args);
        va_end(args);

        fputc('\n', gLog);
        fflush(gLog);
    }

    ID3D12Device* gDredDevice = nullptr;

    void LogDredDiagnostics()
    {
        if (!gDredDevice) return;
        const HRESULT reason = gDredDevice->GetDeviceRemovedReason();
        Log("D3D12 DeviceRemovedReason: 0x%08X", unsigned(reason));
        ComPtr<ID3D12DeviceRemovedExtendedData> dred;
        if (FAILED(gDredDevice->QueryInterface(IID_PPV_ARGS(&dred))) || !dred)
            return;
        D3D12_DRED_PAGE_FAULT_OUTPUT pf{};
        if (SUCCEEDED(dred->GetPageFaultAllocationOutput(&pf)) && pf.PageFaultVA)
        {
            Log("DRED PageFault VA: 0x%016llX", static_cast<unsigned long long>(pf.PageFaultVA));
            int logged = 0;
            for (auto* node = pf.pHeadExistingAllocationNode; node && logged < 6; node = node->pNext, ++logged)
                Log("DRED existing alloc: type %d name '%ls' '%s'", int(node->AllocationType),
                    node->ObjectNameW ? node->ObjectNameW : L"",
                    node->ObjectNameA ? node->ObjectNameA : "");
            logged = 0;
            for (auto* node = pf.pHeadRecentFreedAllocationNode; node && logged < 6; node = node->pNext, ++logged)
                Log("DRED freed alloc: type %d name '%ls' '%s'", int(node->AllocationType),
                    node->ObjectNameW ? node->ObjectNameW : L"",
                    node->ObjectNameA ? node->ObjectNameA : "");
        }
        D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT bc{};
        if (SUCCEEDED(dred->GetAutoBreadcrumbsOutput(&bc)))
        {
            int nodes = 0;
            for (auto* node = bc.pHeadAutoBreadcrumbNode; node && nodes < 12; node = node->pNext)
            {
                if (!node->pLastBreadcrumbValue || !node->pCommandHistory || !node->BreadcrumbCount)
                    continue;
                const UINT32 done = *node->pLastBreadcrumbValue;
                if (done >= node->BreadcrumbCount) continue;
                ++nodes;
                char ops[256]{};
                size_t pos = 0;
                const UINT32 start = done > 6 ? done - 6 : 0;
                const UINT32 end = (std::min)(node->BreadcrumbCount, done + 6);
                for (UINT32 i = start; i < end && pos + 16 < sizeof(ops); ++i)
                    pos += std::snprintf(ops + pos, sizeof(ops) - pos, i == done ? "[>%d] " : "%d ", int(node->pCommandHistory[i]));
                Log("DRED breadcrumb list '%ls' done %u/%u ops: %s",
                    node->pCommandListDebugNameW ? node->pCommandListDebugNameW : L"",
                    done, node->BreadcrumbCount, ops);
            }
        }
    }

    // -----------------------------------------------------------------------------------------------
    // A broken queue cannot safely recycle command allocators or acknowledge more shared work.
    // The game observes process exit, retires the imports and starts a fresh helper.
    void RequireGpu(bool ok, const char* operation)
    {
        if (ok) return;
        LogDredDiagnostics();
        Log("Retiring helper after GPU failure in %s", operation);
        TerminateProcess(GetCurrentProcess(), ERROR_DEVICE_NOT_AVAILABLE);
        std::abort();
    }

    double ClockMs()
    {
        static const double scale = [] {
            LARGE_INTEGER hz{};
            QueryPerformanceFrequency(&hz);
            return 1000.0 / double(hz.QuadPart);
        }();
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        return double(now.QuadPart) * scale;
    }

    int64_t FrameQpc()
    {
        LARGE_INTEGER qpc{};
        QueryPerformanceCounter(&qpc);
        return qpc.QuadPart;
    }

    struct CpuInterval
    {
        double total{}, peak{};
        unsigned samples{};

        void Record(const char* label, double start)
        {
            if (!start) return;
            const double ms = ClockMs() - start;
            total += ms;
            peak = std::max(peak, ms);
            if (++samples >= 300)
            {
                Log("FG CPU %s over %u frames: %.3f ms average, %.3f ms maximum", label, samples, total / samples, peak);
                *this = {};
            }
        }
    };

    // Connection to the game

    struct Connection
    {
        HANDLE mapping = nullptr;
        HANDLE request = nullptr;
        HANDLE response = nullptr;
        HANDLE game = nullptr;
        Protocol::Shared* shared = nullptr;

        bool Open(const std::wstring& name)
        {
            mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, (name + Protocol::MappingSuffix).c_str());
            request = OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, (name + Protocol::RequestSuffix).c_str());
            response = OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, (name + Protocol::ResponseSuffix).c_str());
            if (!mapping || !request || !response)
                return false;

            shared = static_cast<Protocol::Shared*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Protocol::Shared)));
            if (!shared || shared->Version != Protocol::Version)
                return false;

            game = OpenProcess(SYNCHRONIZE | PROCESS_DUP_HANDLE, FALSE, shared->GameProcessId);
            return game != nullptr;
        }

        // serial: of the request answered. The game may already have written the next one while this was worked on.
        void Respond(Protocol::Status status, uint32_t serial)
        {
            shared->ResponseStatus = status;
            MemoryBarrier();
            shared->ResponseSerial = serial;
            MemoryBarrier();
            SetEvent(response);
        }

        void Message(const char* format, ...)
        {
            va_list args;
            va_start(args, format);
            vsnprintf(shared->Message, sizeof(shared->Message), format, args);
            va_end(args);
            Log("%s", shared->Message);
        }
    };

    // -----------------------------------------------------------------------------------------------
    // D3D12

    struct SharedTexture
    {
        ComPtr<ID3D12Resource> resource;
        HANDLE handle = nullptr;
    };

    class Device
    {
    public:
        ComPtr<IDXGIAdapter1> adapter;
        ComPtr<ID3D12Device> device;
        ComPtr<ID3D12Fence> inputFence;     // signalled by the game when the inputs are copied
        ComPtr<ID3D12Fence> outputFence;    // signalled here when the output is ready, by both queues in order
        ComPtr<ID3D12Fence> presentFence;   // presentation: signalled by the present thread once Present and HudLess are free
        HANDLE presentFenceHandle = nullptr;
        ComPtr<ID3D12Fence> generatedFence; // presentation: Generate done, for the present thread; this process only
        uint64_t generatedValue = 0;
        ComPtr<ID3D12Fence> localFence;
        uint64_t localValue = 0;
        HANDLE fenceEvent = nullptr;

        // Command lists of the frames, on a queue each: Evaluate on the direct queue, Generate on the compute queue with
        // asyncGeneration, where the GPU can run it beside the game's next frame, on the direct queue otherwise. Their
        // allocators are reused once the GPU finished with them.
        static constexpr uint32_t Frames = 6;
        enum class Work : uint32_t { None, Evaluate, Generate, Present };
        struct Ring
        {
            ComPtr<ID3D12CommandQueue> queue;
            std::array<ComPtr<ID3D12CommandAllocator>, Frames> allocators;
            std::array<uint64_t, Frames> allocatorValues{};
            std::array<ID3D12Fence*, Frames> allocatorFences{};   // the fence allocatorValues is of; null: FrameFence()
            ComPtr<ID3D12GraphicsCommandList> list;
            uint32_t frame = 0;
            uint64_t lastSignal = 0;        // the last value of the shared fence it was given to signal
            // Timestamps, see below
            uint32_t stampBase = 0;
            double ticksPerMs = 0.0;
            std::array<uint32_t, Frames> stampCounts{};
            std::array<Work, Frames> stampWork{};
            struct Trace
            {
                uint64_t id{};
                bool beforeWait=false, end=false;
            };
            std::array<Trace,Frames> trace{};
            std::array<ComPtr<ID3D12GraphicsCommandList>,Frames> markers;

            bool Create(ID3D12Device* device, D3D12_COMMAND_LIST_TYPE type)
            {
                D3D12_COMMAND_QUEUE_DESC queueDesc{};
                queueDesc.Type = type;
                if (FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue))))
                    return false;
                for (auto& allocator : allocators)
                    if (FAILED(device->CreateCommandAllocator(type, IID_PPV_ARGS(&allocator))))
                        return false;
                if (FAILED(device->CreateCommandList(0, type, allocators[0].Get(), nullptr, IID_PPV_ARGS(&list))))
                    return false;
                if (FAILED(list->Close())) return false;
                uint64_t frequency = 0;
                if (SUCCEEDED(queue->GetTimestampFrequency(&frequency)) && frequency)
                    ticksPerMs = static_cast<double>(frequency) / 1000.0;
                return true;
            }
        };
        RenderScene::DX12::AsyncFog<Frames> fog;
        Ring direct;
        Ring compute;                       // its queue is empty when it could not be made
        Ring* current = &direct;            // the ring of the frame being recorded
        bool asyncGeneration = false;
        ComPtr<ID3D12CommandQueue> queue;   // the direct one, for immediate work
        ComPtr<ID3D12GraphicsCommandList> list;

        std::array<SharedTexture, static_cast<size_t>(Protocol::Texture::Count)> textures;
        HANDLE inputFenceHandle = nullptr;
        HANDLE outputFenceHandle = nullptr;

        // GPU time of the helper's own work, a few timestamps a command list, read back once its allocator is reused
        // and logged every 300 frames: what the upscaler and the frame generation cost without the copies and the
        // waits on the game's side
        // Four existing stage boundaries, plus the end of the command list
        // and a diagnostic timestamp immediately before the input fence.
        static constexpr uint32_t StampsPerFrame = 6;
        ComPtr<ID3D12QueryHeap> queryHeap;
        ComPtr<ID3D12Resource> queryReadback;
        const uint64_t* queryData = nullptr;
        struct GpuStats
        {
            uint32_t evaluates = 0, generates = 0, prepares = 0, asyncGenerates = 0;
            double inputsMs = 0.0, upscale = 0.0, prepare = 0.0, generate = 0.0, evaluateList = 0.0, generateList = 0.0;
            double upscaleMax = 0.0, generateMax = 0.0;
        } gpuStats;

        void CreateTimestamps()
        {
            constexpr uint32_t count = 2 * Frames * StampsPerFrame;
            D3D12_QUERY_HEAP_DESC heapDesc{};
            heapDesc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
            heapDesc.Count = count;
            if (FAILED(device->CreateQueryHeap(&heapDesc, IID_PPV_ARGS(&queryHeap))))
                return;

            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = D3D12_HEAP_TYPE_READBACK;
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            desc.Width = sizeof(uint64_t) * count;
            desc.Height = 1;
            desc.DepthOrArraySize = 1;
            desc.MipLevels = 1;
            desc.SampleDesc.Count = 1;
            desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            void* mapped = nullptr;
            if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&queryReadback))) ||
                FAILED(queryReadback->Map(0, nullptr, &mapped)) || !mapped)
            {
                queryHeap.Reset();
                queryReadback.Reset();
                return;
            }
            queryData = static_cast<const uint64_t*>(mapped);
            direct.stampBase = 0;
            compute.stampBase = Frames * StampsPerFrame;
        }

        // A timestamp in the frame's command list
        void Stamp(ID3D12GraphicsCommandList* cmd)
        {
            auto& r = *current;
            if (!queryHeap || !r.ticksPerMs || r.stampCounts[r.frame] >= 4u)
                return;
            cmd->EndQuery(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, r.stampBase + r.frame * StampsPerFrame + r.stampCounts[r.frame]++);
        }

        // The extra marker includes the queue submission gap around Wait.
        void MarkBeforeInput(Ring& r)
        {
            const auto slot=r.frame;
            if (!r.trace[slot].id || !queryHeap || &r!=&direct) return;
            auto& marker=r.markers[slot];
            // The main list is closed and the allocator is fenced by this
            // same slot. Failure to allocate instrumentation is nonfatal.
            if (!marker)
            {
                if (FAILED(device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,r.allocators[slot].Get(),
                    nullptr,IID_PPV_ARGS(&marker)))) return;
            }
            else if (FAILED(marker->Reset(r.allocators[slot].Get(),nullptr))) return;
            const auto index=r.stampBase+slot*StampsPerFrame+5;
            marker->EndQuery(queryHeap.Get(),D3D12_QUERY_TYPE_TIMESTAMP,index);
            marker->ResolveQueryData(queryHeap.Get(),D3D12_QUERY_TYPE_TIMESTAMP,index,1,queryReadback.Get(),8ull*index);
            if (FAILED(marker->Close())) { marker.Reset(); return; }
            ID3D12CommandList* lists[]={marker.Get()};
            r.queue->ExecuteCommandLists(1,lists);
            r.trace[slot].beforeWait=true;
        }

        void ResolveStamps()
        {
            auto& r = *current;
            auto first = r.stampBase + r.frame * StampsPerFrame;
            if (r.trace[r.frame].id && queryHeap && r.stampCounts[r.frame])
            {
                auto* last=fog.pending ? fog.tail.Get() : r.list.Get();
                last->EndQuery(queryHeap.Get(),D3D12_QUERY_TYPE_TIMESTAMP,first+4);
                last->ResolveQueryData(queryHeap.Get(),D3D12_QUERY_TYPE_TIMESTAMP,first+4,1,queryReadback.Get(),8ull*(first+4));
                r.trace[r.frame].end=true;
            }
            if (queryHeap && r.stampCounts[r.frame])
                (fog.pending ? fog.tail.Get() : r.list.Get())->ResolveQueryData(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, first, r.stampCounts[r.frame], queryReadback.Get(),
                    sizeof(uint64_t) * first);
        }

        // The timestamps of a frame the GPU has finished: Evaluate has start, inputs ready, upscaled, prepared; Generate start, generated
        void ReadStamps(Ring& r, uint32_t slot)
        {
            auto count = r.stampCounts[slot];
            auto work = r.stampWork[slot];
            r.stampCounts[slot] = 0;
            r.stampWork[slot] = Work::None;
            if (!queryData || count < 2)
                return;
            auto t = queryData + r.stampBase + slot * StampsPerFrame;
            auto ms = [&](uint32_t from, uint32_t to) { return t[to] > t[from] ? static_cast<double>(t[to] - t[from]) / r.ticksPerMs : 0.0; };
            auto& g = gpuStats;
            if (work == Work::Evaluate && count >= 3)
            {
                const auto& trace=r.trace[slot];
                if (trace.id && trace.end)
                {
                    uint64_t gpu=0,qpc=0;
                    const auto a=FrameQpc();
                    if (FAILED(r.queue->GetClockCalibration(&gpu,&qpc))) qpc=0;
                    const auto b=FrameQpc();
                    Log("DX12 gpu_id=%llu slot=%u start_tick=%llu end_tick=%llu wait_tick=%llu wait_span_ms=%.6f inputs_ms=%.6f upscale_ms=%.6f evaluate_ms=%.6f gpu_ref=%llu qpc_ref=%llu calibration_ticks=%lld ticks_ms=%.6f",
                        trace.id,slot,t[0],t[4],trace.beforeWait?t[5]:0ull,trace.beforeWait?ms(5,0):-1.,
                        ms(0,1),ms(1,2),ms(0,4),gpu,qpc,b-a,r.ticksPerMs);
                }
                ++g.evaluates;
                g.inputsMs += ms(0, 1);
                auto upscale = ms(1, 2);
                g.upscale += upscale;
                g.upscaleMax = std::max(g.upscaleMax, upscale);
                if (count >= 4)
                {
                    ++g.prepares;
                    g.prepare += ms(2, 3);
                }
                g.evaluateList += ms(0, count - 1);
            }
            else if (work == Work::Generate)
            {
                ++g.generates;
                g.asyncGenerates += &r == &compute;
                auto generate = ms(0, 1);
                g.generate += generate;
                g.generateMax = std::max(g.generateMax, generate);
                g.generateList += ms(0, count - 1);
            }

            if (g.evaluates >= 300)
            {
                Log("GPU milliseconds of the helper's work over %u frames: DXR and inputs %.3f, upscaler %.3f (%.3f at most), Evaluate's command list %.3f",
                    g.evaluates, g.inputsMs / g.evaluates, g.upscale / g.evaluates, g.upscaleMax, g.evaluateList / g.evaluates);
                if (g.prepares)
                    Log("  frame generation: prepare %.3f over %u frames, generate %.3f (%.3f at most) over %u frames (%u on the compute queue), Generate's command list %.3f",
                        g.prepare / g.prepares, g.prepares, g.generates ? g.generate / g.generates : 0.0, g.generateMax, g.generates, g.asyncGenerates,
                        g.generates ? g.generateList / g.generates : 0.0);
                g = {};
            }
        }

        // Wine (see the protocol): the shared textures have no UAV flag, which keeps them plain for the game's Vulkan
        // import, the upscaler and the frame generation write into uavs, which are copied into the shared textures.
        // The shared fences are then the game's semaphores, or without them (cpuSync) the GPU work is waited for on the CPU.
        bool wine = false;
        bool cpuSync = false;
        std::array<ComPtr<ID3D12Resource>, static_cast<size_t>(Protocol::Texture::Count)> uavs;

        ComPtr<IDXGIFactory4> factory;      // also makes the swap chain of the presentation

        bool Create(LUID luid)
        {
            if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))))
                return false;
            if (FAILED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter))))
                return false;
            {
                ComPtr<ID3D12DeviceRemovedExtendedDataSettings> dredSettings;
                if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dredSettings))) && dredSettings)
                {
                    dredSettings->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
                    dredSettings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
                }
            }
            if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device))))
                return false;
            gDredDevice = device.Get();

            if (!direct.Create(device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT))
                return false;
            queue = direct.queue;
            list = direct.list;
            if (!compute.Create(device.Get(), D3D12_COMMAND_LIST_TYPE_COMPUTE))
            {
                Log("No compute queue: the frame generation runs on the direct queue");
                compute = {};
            }

            if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&localFence))) ||
                FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&generatedFence))))
                return false;

            CreateTimestamps();
            fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            return fenceEvent != nullptr;
        }

        bool WaitFence(ID3D12Fence* fence, uint64_t value, DWORD timeout)
        {
            auto done = fence->GetCompletedValue();
            if (done == UINT64_MAX) return false;
            if (done >= value) return true;
            if (FAILED(fence->SetEventOnCompletion(value, fenceEvent)) ||
                WaitForSingleObject(fenceEvent, timeout) != WAIT_OBJECT_0) return false;
            done = fence->GetCompletedValue();
            return done != UINT64_MAX && done >= value;
        }

        // Command list for immediate work, e.g. feature creation, waited for on the CPU
        ID3D12GraphicsCommandList* BeginImmediate()
        {
            RequireGpu(WaitFence(localFence.Get(), localValue, 5000) && SUCCEEDED(direct.allocators[0]->Reset()) &&
                SUCCEEDED(list->Reset(direct.allocators[0].Get(), nullptr)), "immediate allocator");
            return list.Get();
        }

        bool SubmitImmediate()
        {
            if (FAILED(list->Close()))
                return false;
            ID3D12CommandList* lists[] = { list.Get() };
            queue->ExecuteCommandLists(1, lists);
            RequireGpu(SUCCEEDED(queue->Signal(localFence.Get(), ++localValue)), "queue submission");
            return WaitFence(localFence.Get(), localValue, 10000);
        }

        // Command list of one frame
        ID3D12GraphicsCommandList* BeginFrame(Work work)
        {
            fog.pending = false;
            current = work == Work::Generate && asyncGeneration && compute.queue ? &compute : &direct;
            auto& r = *current;
            r.frame = (r.frame + 1) % Frames;
            auto fence = r.allocatorFences[r.frame] ? r.allocatorFences[r.frame] : FrameFence();
            if (fence)
                RequireGpu(WaitFence(fence, r.allocatorValues[r.frame], 2000), "frame fence");
            // Timestamps the GPU wrote: only once it is past the frame
            if (r.stampCounts[r.frame] && fence && fence->GetCompletedValue() >= r.allocatorValues[r.frame])
                ReadStamps(r, r.frame);
            r.stampCounts[r.frame] = 0;
            r.stampWork[r.frame] = work;
            r.trace[r.frame]={};
            RequireGpu(SUCCEEDED(r.allocators[r.frame]->Reset()) &&
                SUCCEEDED(r.list->Reset(r.allocators[r.frame].Get(), nullptr)), "frame allocator");
            return r.list.Get();
        }

        // The fence the frames' allocators are tracked with
        ID3D12Fence* FrameFence()
        {
            return cpuSync ? localFence.Get() : outputFence.Get();
        }

        void ExecuteFrameLists(Ring& r)
        {
            ID3D12CommandList* prefix[] = { r.list.Get() };
            if (!fog.pending)
            {
                r.queue->ExecuteCommandLists(1, prefix);
                return;
            }

            // The input wait and scene uploads precede ready. Only resolve
            // and its consumers need to wait for the integrated volume.
            const auto serial = ++fog.serial;
            RequireGpu(SUCCEEDED(r.queue->Signal(fog.ready.Get(), serial)), "fog inputs");
            RequireGpu(SUCCEEDED(compute.queue->Wait(fog.ready.Get(), serial)), "fog input wait");
            if (fog.split)
            {
                ID3D12CommandList* inputs[] = { fog.lightingInputs.Get() };
                compute.queue->ExecuteCommandLists(1, inputs);
                RequireGpu(SUCCEEDED(compute.queue->Signal(fog.lightingReady.Get(), serial)), "lighting inputs");
            }
            ID3D12CommandList* volume[] = { fog.integrate.Get() };
            compute.queue->ExecuteCommandLists(1, volume);
            RequireGpu(SUCCEEDED(compute.queue->Signal(fog.done.Get(), serial)), "fog complete");
            r.queue->ExecuteCommandLists(1, prefix);
            if (fog.split)
            {
                RequireGpu(SUCCEEDED(r.queue->Wait(fog.lightingReady.Get(), serial)), "lighting input wait");
                ID3D12CommandList* lighting[] = { fog.shade.Get() };
                r.queue->ExecuteCommandLists(1, lighting);
            }
            RequireGpu(SUCCEEDED(r.queue->Wait(fog.done.Get(), serial)), "fog resolve wait");
            ID3D12CommandList* tail[] = { fog.tail.Get() };
            r.queue->ExecuteCommandLists(1, tail);
            fog.pending = false;
        }

        // Wine: runs the frame and waits for it, the game copies the output once Evaluate is answered
        bool SubmitFrameAndWait()
        {
            auto& r = *current;
            ResolveStamps();
            if (FAILED((fog.pending ? fog.tail.Get() : r.list.Get())->Close()))
                return false;
            ExecuteFrameLists(r);
            RequireGpu(SUCCEEDED(r.queue->Signal(localFence.Get(), ++localValue)), "queue submission");
            r.allocatorValues[r.frame] = localValue;
            r.allocatorFences[r.frame] = nullptr;
            RequireGpu(WaitFence(localFence.Get(), localValue, 2000), "CPU sync");
            return true;
        }

        void SubmitFrame(uint64_t waitValue, uint64_t signalValue, bool execute)
        {
            auto& r = *current;
            ResolveStamps();
            RequireGpu(SUCCEEDED((fog.pending ? fog.tail.Get() : r.list.Get())->Close()), "queue submission");
            if (execute && r.trace[r.frame].id) MarkBeforeInput(r);
            RequireGpu(SUCCEEDED(r.queue->Wait(inputFence.Get(), waitValue)), "queue submission");
            if (!execute) r.stampCounts[r.frame] = 0;
            if (execute) ExecuteFrameLists(r);
            // The output fence only goes up: the value given to the other queue before this one is signalled first, or
            // this one's would let the game take that queue's frame before it is ready. The work itself still overlaps.
            // Only this process signals it, so the wait can't be passed by a value of the game's.
            auto& other = &r == &direct ? compute : direct;
            if (other.queue && other.lastSignal)
                RequireGpu(SUCCEEDED(r.queue->Wait(outputFence.Get(), other.lastSignal)), "queue submission");
            RequireGpu(SUCCEEDED(r.queue->Signal(outputFence.Get(), signalValue)), "queue submission");
            r.lastSignal = signalValue;
            r.allocatorValues[r.frame] = signalValue;
            r.allocatorFences[r.frame] = nullptr;
        }

        // Generate for the presentation: once the game's copies are in, signals generatedFence, which the present thread
        // waits for; the game waits for nothing of it. Returns the value.
        uint64_t SubmitGenerated(uint64_t waitValue, bool execute)
        {
            auto& r = *current;
            ResolveStamps();
            RequireGpu(SUCCEEDED(r.list->Close()), "queue submission");
            RequireGpu(SUCCEEDED(r.queue->Wait(inputFence.Get(), waitValue)), "queue submission");
            if (!execute) r.stampCounts[r.frame] = 0;
            if (execute)
            {
                ID3D12CommandList* lists[] = { r.list.Get() };
                r.queue->ExecuteCommandLists(1, lists);
            }
            RequireGpu(SUCCEEDED(r.queue->Signal(generatedFence.Get(), ++generatedValue)), "queue submission");
            r.allocatorValues[r.frame] = generatedValue;
            r.allocatorFences[r.frame] = generatedFence.Get();
            return generatedValue;
        }

        void ReleaseTextures()
        {
            // The game has already imported or dropped its duplicates
            // Both queues were flushed by the caller. Generated and output fence values are unrelated.
            for (auto& texture : textures)
            {
                if (texture.handle)
                    CloseHandle(texture.handle);
                texture = {};
            }
            for (auto& uav : uavs)
                uav.Reset();
            for (auto handle : { &inputFenceHandle, &outputFenceHandle })
            {
                if (*handle)
                    CloseHandle(*handle);
                *handle = nullptr;
            }
            if (presentFenceHandle)
                CloseHandle(presentFenceHandle);
            presentFenceHandle = nullptr;
            inputFence.Reset();
            outputFence.Reset();
            presentFence.Reset();
            for (auto ring : { &direct, &compute })
            {
                ring->allocatorValues.fill(0);
                ring->allocatorFences.fill(nullptr);
                ring->lastSignal = 0;
            }
        }

        // A shader can write the format through a typed UAV
        bool CanWrite(DXGI_FORMAT format)
        {
            D3D12_FEATURE_DATA_FORMAT_SUPPORT support{ format };
            return SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) &&
                (support.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) && (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE);
        }

        bool CreateTexture(Protocol::Texture index, uint32_t width, uint32_t height, DXGI_FORMAT format, bool unorderedAccess)
        {
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = D3D12_HEAP_TYPE_DEFAULT;

            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            desc.Width = width;
            desc.Height = height;
            desc.DepthOrArraySize = 1;
            desc.MipLevels = 1;
            desc.Format = format;
            desc.SampleDesc.Count = 1;
            desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            desc.Flags = unorderedAccess && !wine ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;

            auto& texture = textures[static_cast<size_t>(index)];
            if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&texture.resource))))
                return false;
            // vkd3d-proton only makes textures shareable with another process: a buffer gets an empty handle
            if (FAILED(device->CreateSharedHandle(texture.resource.Get(), nullptr, GENERIC_ALL, nullptr, &texture.handle)) || !texture.handle)
                return false;

            if (wine && unorderedAccess)
            {
                desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&uavs[static_cast<size_t>(index)]))))
                    return false;
            }
            return true;
        }

        void ReleaseTexture(Protocol::Texture index)
        {
            auto& texture = textures[static_cast<size_t>(index)];
            if (texture.handle)
                CloseHandle(texture.handle);
            texture = {};
            uavs[static_cast<size_t>(index)].Reset();
        }

        void ReportVideoMemory() const
        {
            ComPtr<IDXGIAdapter3> memory;
            DXGI_QUERY_VIDEO_MEMORY_INFO info{};
            if (adapter && SUCCEEDED(adapter.As(&memory)) &&
                SUCCEEDED(memory->QueryVideoMemoryInfo(0,DXGI_MEMORY_SEGMENT_GROUP_LOCAL,&info)))
                Log("DX12 local memory MiB usage %.1f budget %.1f",info.CurrentUsage/1048576.,info.Budget/1048576.);
        }

        uint64_t AllocationSize(Protocol::Texture index)
        {
            auto& resource = textures[static_cast<size_t>(index)].resource;
            if (!resource)
                return 0;
            auto desc = resource->GetDesc();
            return device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
        }

        // Wine: what the upscaler or the frame generation wrote into the shared texture, both in the common state
        // before and after
        void CopyFromUav(ID3D12GraphicsCommandList* cmd, Protocol::Texture index)
        {
            auto shared = textures[static_cast<size_t>(index)].resource.Get();
            auto uav = uavs[static_cast<size_t>(index)].Get();
            D3D12_RESOURCE_BARRIER barriers[2]{};
            for (auto& barrier : barriers)
            {
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
            }
            barriers[0].Transition.pResource = uav;
            barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            barriers[1].Transition.pResource = shared;
            barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            cmd->ResourceBarrier(2, barriers);
            cmd->CopyResource(shared, uav);
            for (auto& barrier : barriers)
            {
                barrier.Transition.StateBefore = barrier.Transition.StateAfter;
                barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
            }
            cmd->ResourceBarrier(2, barriers);
        }

        bool CreateSharedFence(ComPtr<ID3D12Fence>& fence, HANDLE& handle)
        {
            if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence))))
                return false;
            return SUCCEEDED(device->CreateSharedHandle(fence.Get(), nullptr, GENERIC_ALL, nullptr, &handle));
        }

        bool CreateSharedFences()
        {
            return CreateSharedFence(inputFence, inputFenceHandle) && CreateSharedFence(outputFence, outputFenceHandle);
        }

        // Both queues done with everything submitted so far: before what their work uses goes, the upscaler's and the
        // frame generation's contexts among it (a Generate the game dropped is waited for by nobody else)
        bool Flush()
        {
            if (device && device->GetDeviceRemovedReason() != S_OK)
                return false;
            if (!localFence)
                return true;
            bool done = true;
            for (auto& q : { direct.queue, compute.queue })
            {
                if (q && (FAILED(q->Signal(localFence.Get(), ++localValue)) || !WaitFence(localFence.Get(), localValue, 2000)))
                    done = false;
            }
            return done;
        }

        // What the upscaler and the frame generation read and write
        ID3D12Resource* Texture(Protocol::Texture index)
        {
            if (auto& uav = uavs[static_cast<size_t>(index)])
                return uav.Get();
            return textures[static_cast<size_t>(index)].resource.Get();
        }

        // The textures of one pass from the common state to their use, or back
        void Transition(ID3D12GraphicsCommandList* cmd, bool toUse, std::initializer_list<Protocol::Texture> indices)
        {
            D3D12_RESOURCE_BARRIER barriers[static_cast<size_t>(Protocol::Texture::Count)]{};
            UINT count = 0;
            for (auto index : indices)
            {
                auto resource = Texture(index);
                if (!resource)
                    continue;
                auto written = index == Protocol::Texture::Output || index == Protocol::Texture::Generated ||
                    index == Protocol::Texture::RtReflection || index == Protocol::Texture::RtGlassReflection;
                auto use = written ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                auto& barrier = barriers[count++];
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                barrier.Transition.pResource = resource;
                barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                barrier.Transition.StateBefore = toUse ? D3D12_RESOURCE_STATE_COMMON : use;
                barrier.Transition.StateAfter = toUse ? use : D3D12_RESOURCE_STATE_COMMON;
            }
            if (count)
                cmd->ResourceBarrier(count, barriers);
        }
    };

    // -----------------------------------------------------------------------------------------------
    // Frame parameters

    struct FrameParams
    {
        ID3D12Resource* rasterDepth = nullptr;
        ID3D12Resource* rasterMotion = nullptr;
        ID3D12Resource* litColor = nullptr;
        ID3D12Resource* motion = nullptr;
        ID3D12Resource* mask = nullptr;
        ID3D12Resource* composition = nullptr;
        uint32_t width = 0;           // render size
        uint32_t height = 0;
        uint32_t outputWidth = 0;
        uint32_t outputHeight = 0;
        float jitterX = 0.0f;
        float jitterY = 0.0f;
        float motionScaleX = 1.0f;
        float motionScaleY = 1.0f;
        float cameraNear = 0.1f;
        float cameraFar = 1000.0f;
        float cameraFovY = 1.0f;
        float frameTimeMs = 16.6f;
        float sharpness = 0.0f;
        bool reset = false;
        bool reactive = false;
        // Frame generation
        float cameraPosition[3]{};
        float cameraUp[3]{};
        float cameraRight[3]{};
        float cameraForward[3]{};
        uint64_t frameId = 0;
        bool hudLess = false;
    };

    // -----------------------------------------------------------------------------------------------
    #include "upscaleinputs.hpp"

    // NVIDIA DLSS

    class DLSS
    {
        ID3D12Device* device = nullptr;
        NVSDK_NGX_Parameter* capabilities = nullptr;
        NVSDK_NGX_Parameter* parameters = nullptr;
        NVSDK_NGX_Handle* feature = nullptr;
        bool initialized = false;

        // NGX keeps using the feature search paths after initialization
        std::vector<std::wstring> paths;
        std::vector<const wchar_t*> pathPointers;

    public:
        bool available = false;

        bool Init(ID3D12Device* d3d, const std::vector<std::wstring>& searchPaths, const std::wstring& dataPath, std::string& message)
        {
            device = d3d;

            paths = searchPaths;
            pathPointers.clear();
            for (auto& path : paths)
                pathPointers.push_back(path.c_str());

            NVSDK_NGX_FeatureCommonInfo info{};
            info.PathListInfo.Path = pathPointers.data();
            info.PathListInfo.Length = static_cast<unsigned int>(pathPointers.size());

            // Identifies this integration to NGX, a project id is only needed for NVIDIA-registered titles
            auto result = NVSDK_NGX_D3D12_Init_with_ProjectID("1b4f6c2e-9a3d-4e57-8c21-6f0d3b7a9e14", NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0",
                dataPath.c_str(), device, &info, NVSDK_NGX_Version_API);
            if (NVSDK_NGX_FAILED(result))
            {
                message = "NGX initialization failed: " + std::to_string(static_cast<uint32_t>(result));
                return false;
            }
            initialized = true;

            if (NVSDK_NGX_FAILED(NVSDK_NGX_D3D12_GetCapabilityParameters(&capabilities)) || !capabilities)
            {
                message = "NGX capability parameters are not available";
                return false;
            }

            int supported = 0;
            int needsUpdatedDriver = 0;
            NVSDK_NGX_Parameter_GetI(capabilities, NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &needsUpdatedDriver);
            auto queried = NVSDK_NGX_Parameter_GetI(capabilities, NVSDK_NGX_Parameter_SuperSampling_Available, &supported);
            if (NVSDK_NGX_FAILED(queried) || !supported)
            {
                message = needsUpdatedDriver ? "DLSS needs a newer NVIDIA driver" : "DLSS is not supported: no RTX GPU or nvngx_dlss.dll not found";
                return false;
            }

            if (NVSDK_NGX_FAILED(NVSDK_NGX_D3D12_AllocateParameters(&parameters)) || !parameters)
            {
                message = "NGX parameters could not be allocated";
                return false;
            }

            available = true;
            message = "DLSS available";
            return true;
        }

        // The quality mode nearest to the render scale; DLAA when nothing is upscaled
        static NVSDK_NGX_PerfQuality_Value PerfQuality(uint32_t width, uint32_t outputWidth)
        {
            if (width >= outputWidth)
                return NVSDK_NGX_PerfQuality_Value_DLAA;
            auto scale = static_cast<float>(width) / static_cast<float>(outputWidth);
            if (scale >= 0.62f)
                return NVSDK_NGX_PerfQuality_Value_MaxQuality;
            if (scale >= 0.54f)
                return NVSDK_NGX_PerfQuality_Value_Balanced;
            if (scale >= 0.42f)
                return NVSDK_NGX_PerfQuality_Value_MaxPerf;
            return NVSDK_NGX_PerfQuality_Value_UltraPerformance;
        }

        bool Create(ID3D12GraphicsCommandList* cmd, uint32_t width, uint32_t height, uint32_t outputWidth, uint32_t outputHeight, uint32_t preset)
        {
            Release();

            // The preset applies to whichever quality mode the scale picks
            for (auto hint : { NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality,
                NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance,
                NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality })
                NVSDK_NGX_Parameter_SetUI(parameters, hint, preset);

            NVSDK_NGX_DLSS_Create_Params create{};
            create.Feature.InWidth = width;
            create.Feature.InHeight = height;
            create.Feature.InTargetWidth = outputWidth;
            create.Feature.InTargetHeight = outputHeight;
            create.Feature.InPerfQualityValue = PerfQuality(width, outputWidth);
            // HDR scene color, motion vectors at render resolution without jitter, standard depth
            create.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
            create.InEnableOutputSubrects = false;

            auto result = NGX_D3D12_CREATE_DLSS_EXT(cmd, 1, 1, &feature, parameters, &create);
            if (NVSDK_NGX_FAILED(result))
            {
                Log("DLSS feature creation failed: 0x%08X", static_cast<uint32_t>(result));
                feature = nullptr;
                return false;
            }
            return true;
        }

        bool Evaluate(ID3D12GraphicsCommandList* cmd, Device& d, const FrameParams& frame)
        {
            if (!feature)
                return false;

            NVSDK_NGX_D3D12_DLSS_Eval_Params eval{};
            eval.Feature.pInColor = frame.litColor ? frame.litColor : d.Texture(Protocol::Texture::Color);
            eval.Feature.pInOutput = d.Texture(Protocol::Texture::Output);
            eval.pInDepth = frame.rasterDepth ? frame.rasterDepth : d.Texture(Protocol::Texture::Depth);
            eval.pInMotionVectors = frame.motion ? frame.motion : d.Texture(Protocol::Texture::Motion);
            eval.InJitterOffsetX = frame.jitterX;
            eval.InJitterOffsetY = frame.jitterY;
            eval.InRenderSubrectDimensions = { frame.width, frame.height };
            eval.InReset = frame.reset ? 1 : 0;
            eval.InMVScaleX = frame.motionScaleX;
            eval.InMVScaleY = frame.motionScaleY;
            eval.InPreExposure = 1.0f;
            eval.InExposureScale = 1.0f;
            eval.InFrameTimeDeltaInMsec = frame.frameTimeMs;

            auto result = NGX_D3D12_EVALUATE_DLSS_EXT(cmd, feature, parameters, &eval);
            if (NVSDK_NGX_FAILED(result))
            {
                Log("DLSS evaluation failed: 0x%08X", static_cast<uint32_t>(result));
                return false;
            }
            return true;
        }

        void Release()
        {
            if (feature)
                NVSDK_NGX_D3D12_ReleaseFeature(feature);
            feature = nullptr;
        }

        void Shutdown()
        {
            Release();
            if (parameters)
                NVSDK_NGX_D3D12_DestroyParameters(parameters);
            if (capabilities)
                NVSDK_NGX_D3D12_DestroyParameters(capabilities);
            parameters = nullptr;
            capabilities = nullptr;
            if (initialized)
                NVSDK_NGX_D3D12_Shutdown1(device);
            initialized = false;
        }
    };

    // -----------------------------------------------------------------------------------------------
    // AMD FSR, through the FidelityFX API runtime supplied by the user

    class FSR
    {
        HMODULE module = nullptr;
        ffxFunctions functions{};
        ffxContext context = nullptr;
        ffxContext frameGeneration = nullptr;
        ID3D12Device* device = nullptr;
        uint32_t displayWidth = 0;
        uint32_t displayHeight = 0;

        // AMD's frame generation swap chain (ConfigureFlags::AmdPacing), while it exists, and what its callback needs
        ffxContext swapChainContext = nullptr;
        IDXGISwapChain4* amdSwapChain = nullptr;    // the reference is the Display's
        ID3D12Resource* swapChainHudLess = nullptr; // configured for the frame it generates, moved into the read state there
        bool swapChainReset = false;
        bool swapChainEnabled = false;              // generating, as configured last

        // The versions of an effect the runtime has for this GPU, logged
        uint64_t LogVersions(uint64_t createDescType, const char* effect)
        {
            uint64_t count = 0;
            ffxQueryDescGetVersions versions{};
            versions.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
            versions.createDescType = createDescType;
            versions.device = device;
            versions.outputCount = &count;
            if (functions.Query(nullptr, &versions.header) != FFX_API_RETURN_OK || count == 0)
                return 0;

            std::vector<uint64_t> ids(count);
            std::vector<const char*> names(count);
            versions.versionIds = ids.data();
            versions.versionNames = names.data();
            if (functions.Query(nullptr, &versions.header) == FFX_API_RETURN_OK)
                for (uint64_t i = 0; i < count; ++i)
                    Log("%s version available: %s", effect, names[i] ? names[i] : "?");
            return count;
        }

    public:
        bool available = false;
        bool frameGenerationAvailable = false;

        bool Init(ID3D12Device* d3d, const std::vector<std::wstring>& searchPaths, std::string& message)
        {
            device = d3d;

            // FidelityFX SDK 2.x ships a small loader next to the effect libraries, 1.1 a single library
            for (auto& dir : searchPaths)
            {
                for (auto name : { L"amd_fidelityfx_loader_dx12.dll", L"amd_fidelityfx_dx12.dll" })
                {
                    auto path = std::filesystem::path(dir) / name;
                    if (!std::filesystem::exists(path))
                        continue;
                    // The loader loads amd_fidelityfx_upscaler_dx12.dll by name later, which has to find it next to the
                    // loader and not only in the helper's folder
                    SetDllDirectoryW(dir.c_str());
                    AddDllDirectory(dir.c_str());
                    module = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
                    if (module)
                    {
                        Log("FidelityFX runtime: %ls", path.c_str());
                        break;
                    }
                }
                if (module)
                    break;
            }

            if (!module)
            {
                message = "FSR is not available: amd_fidelityfx_loader_dx12.dll not found";
                return false;
            }

            ffxLoadFunctions(&functions, module);
            if (!functions.CreateContext || !functions.DestroyContext || !functions.Query || !functions.Dispatch)
            {
                message = "FSR is not available: the FidelityFX runtime has no FidelityFX API exports";
                return false;
            }

            if (LogVersions(FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, "FSR") == 0)
            {
                message = "FSR is not available: the FidelityFX runtime has no upscaler for this GPU";
                return false;
            }

            // amd_fidelityfx_framegeneration_dx12.dll next to the loader
            frameGenerationAvailable = LogVersions(FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION, "Frame generation") != 0;
            if (!frameGenerationAvailable)
                Log("Frame generation is not available: no frame generation in the FidelityFX runtime");

            available = true;
            message = "FSR available";
            return true;
        }

        bool Create(uint32_t width, uint32_t height, uint32_t outputWidth, uint32_t outputHeight, bool dynamic)
        {
            Release();

            ffxCreateBackendDX12Desc backend{};
            backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
            backend.device = device;

            ffxCreateContextDescUpscale create{};
            create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
            create.header.pNext = &backend.header;
            create.flags = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
            // Dynamic resolution: the context is made for the largest render size and each dispatch reads the
            // top-left renderSize part of the inputs, so a smaller frame needs no new context (no history reset)
            if (dynamic)
                create.flags |= FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION;
            create.maxRenderSize = { width, height };
            create.maxUpscaleSize = { outputWidth, outputHeight };

            auto result = functions.CreateContext(&context, &create.header, nullptr);
            if (result != FFX_API_RETURN_OK)
            {
                Log("FSR context creation failed: %u", result);
                context = nullptr;
                return false;
            }

            ffxQueryGetProviderVersion provider{};
            provider.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
            if (functions.Query(&context, &provider.header) == FFX_API_RETURN_OK && provider.versionName)
                Log("FSR provider: %s", provider.versionName);
            return true;
        }

        bool Evaluate(ID3D12GraphicsCommandList* cmd, Device& d, const FrameParams& frame)
        {
            if (!context)
                return false;

            ffxDispatchDescUpscale dispatch{};
            dispatch.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
            dispatch.commandList = cmd;
            dispatch.color = ffxApiGetResourceDX12(frame.litColor ? frame.litColor : d.Texture(Protocol::Texture::Color), FFX_API_RESOURCE_STATE_COMPUTE_READ);
            dispatch.depth = ffxApiGetResourceDX12(frame.rasterDepth ? frame.rasterDepth : d.Texture(Protocol::Texture::Depth), FFX_API_RESOURCE_STATE_COMPUTE_READ);
            dispatch.motionVectors = ffxApiGetResourceDX12(frame.motion ? frame.motion : d.Texture(Protocol::Texture::Motion), FFX_API_RESOURCE_STATE_COMPUTE_READ);
            if (frame.mask || frame.reactive)
                dispatch.reactive = ffxApiGetResourceDX12(frame.mask ? frame.mask : d.Texture(Protocol::Texture::Reactive), FFX_API_RESOURCE_STATE_COMPUTE_READ);
            if (frame.composition)
                dispatch.transparencyAndComposition = ffxApiGetResourceDX12(frame.composition, FFX_API_RESOURCE_STATE_COMPUTE_READ);
            dispatch.output = ffxApiGetResourceDX12(d.Texture(Protocol::Texture::Output), FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
            dispatch.jitterOffset = { frame.jitterX, frame.jitterY };
            dispatch.motionVectorScale = { frame.motionScaleX, frame.motionScaleY };
            dispatch.renderSize = { frame.width, frame.height };
            dispatch.upscaleSize = { frame.outputWidth, frame.outputHeight };
            dispatch.enableSharpening = frame.sharpness > 0.0f;
            dispatch.sharpness = frame.sharpness;
            dispatch.frameTimeDelta = frame.frameTimeMs;
            dispatch.preExposure = 1.0f;
            dispatch.reset = frame.reset;
            dispatch.cameraNear = frame.cameraNear;
            dispatch.cameraFar = frame.cameraFar;
            dispatch.cameraFovAngleVertical = frame.cameraFovY;
            dispatch.viewSpaceToMetersFactor = 1.0f;

            auto result = functions.Dispatch(&context, &dispatch.header);
            if (result != FFX_API_RETURN_OK)
            {
                Log("FSR dispatch failed: %u", result);
                return false;
            }
            return true;
        }

        void Release()
        {
            if (context)
                functions.DestroyContext(&context, nullptr);
            context = nullptr;
        }

        // -------------------------------------------------------------------------------------------
        // Frame generation: the game or the present thread below shows the frames, or AMD's swap chain (AmdPacing), which
        // generates them itself in its Present and paces them

        bool CreateFrameGeneration(uint32_t width, uint32_t height, uint32_t outputWidth, uint32_t outputHeight, bool hdr, bool eightBit)
        {
            ReleaseFrameGeneration();
            if (!frameGenerationAvailable)
                return false;

            ffxCreateBackendDX12Desc backend{};
            backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
            backend.device = device;

            ffxCreateContextDescFrameGenerationVersion version{};
            version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
            version.header.pNext = &backend.header;
            version.version = FFX_FRAMEGENERATION_VERSION;

            // Standard depth, motion vectors at the render size without jitter
            ffxCreateContextDescFrameGeneration create{};
            create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
            create.header.pNext = &version.header;
            create.flags = hdr ? FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE : 0;
            create.displaySize = { outputWidth, outputHeight };
            create.maxRenderSize = { width, height };
            create.backBufferFormat = eightBit ? FFX_API_SURFACE_FORMAT_B8G8R8A8_UNORM : FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT;

            auto result = functions.CreateContext(&frameGeneration, &create.header, nullptr);
            if (result != FFX_API_RETURN_OK)
            {
                Log("Frame generation context creation failed: %u", result);
                frameGeneration = nullptr;
                return false;
            }
            displayWidth = outputWidth;
            displayHeight = outputHeight;

            ffxQueryGetProviderVersion provider{};
            provider.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
            if (functions.Query(&frameGeneration, &provider.header) == FFX_API_RETURN_OK && provider.versionName)
                Log("Frame generation provider: %s", provider.versionName);
            return true;
        }

        bool HasFrameGeneration() const
        {
            return frameGeneration != nullptr;
        }

        // The configuration and the preparation of one frame, with its depth and motion vectors. Must come before
        // GenerateFrame of the same frame.
        bool PrepareFrame(ID3D12GraphicsCommandList* cmd, Device& d, const FrameParams& frame)
        {
            if (!frameGeneration)
                return false;

            // Written by Generate of this frame, read by its dispatch: the HUD is what differs from Present. AMD's swap chain
            // keeps what the last Present chose: it restarts its present thread on every change.
            if (!ConfigureGeneration(amdSwapChain ? swapChainEnabled : true, frame.frameId, frame.hudLess ? d.Texture(Protocol::Texture::HudLess) : nullptr))
                return false;

            ffxDispatchDescFrameGenerationPrepareV2 prepare{};
            prepare.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
            prepare.frameID = frame.frameId;
            prepare.flags = FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;
            prepare.commandList = cmd;
            prepare.renderSize = { frame.width, frame.height };
            prepare.jitterOffset = { frame.jitterX, frame.jitterY };
            prepare.motionVectorScale = { frame.motionScaleX, frame.motionScaleY };
            prepare.frameTimeDelta = frame.frameTimeMs;
            prepare.reset = frame.reset;
            prepare.cameraNear = frame.cameraNear;
            prepare.cameraFar = frame.cameraFar;
            prepare.cameraFovAngleVertical = frame.cameraFovY;
            prepare.viewSpaceToMetersFactor = 1.0f;
            prepare.depth = ffxApiGetResourceDX12(frame.rasterDepth ? frame.rasterDepth : d.Texture(Protocol::Texture::Depth), FFX_API_RESOURCE_STATE_COMPUTE_READ);
            prepare.motionVectors = ffxApiGetResourceDX12(frame.motion ? frame.motion : d.Texture(Protocol::Texture::Motion), FFX_API_RESOURCE_STATE_COMPUTE_READ);
            for (int i = 0; i < 3; ++i)
            {
                prepare.cameraPosition[i] = frame.cameraPosition[i];
                prepare.cameraUp[i] = frame.cameraUp[i];
                prepare.cameraRight[i] = frame.cameraRight[i];
                prepare.cameraForward[i] = frame.cameraForward[i];
            }

            auto result = functions.Dispatch(&frameGeneration, &prepare.header);
            if (result != FFX_API_RETURN_OK)
            {
                static uint32_t reported = 0;
                if (reported++ < 5)
                    Log("Frame generation prepare failed: %u", result);
                return false;
            }
            return true;
        }

        // The frame between the previous Present and this one into Generated
        bool GenerateFrame(ID3D12GraphicsCommandList* cmd, Device& d, uint64_t frameId, bool reset, bool hdr, float maxLuminance)
        {
            if (!frameGeneration)
                return false;

            ffxDispatchDescFrameGeneration dispatch{};
            dispatch.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION;
            dispatch.commandList = cmd;
            dispatch.presentColor = ffxApiGetResourceDX12(d.Texture(Protocol::Texture::Present), FFX_API_RESOURCE_STATE_COMPUTE_READ);
            dispatch.outputs[0] = ffxApiGetResourceDX12(d.Texture(Protocol::Texture::Generated), FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
            dispatch.numGeneratedFrames = 1;
            dispatch.reset = reset;
            dispatch.backbufferTransferFunction = hdr ? FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SCRGB : FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
            dispatch.minMaxLuminance[0] = 0.0f;
            dispatch.minMaxLuminance[1] = maxLuminance;
            dispatch.generationRect = { 0, 0, static_cast<int32_t>(displayWidth), static_cast<int32_t>(displayHeight) };
            dispatch.frameID = frameId;

            auto result = functions.Dispatch(&frameGeneration, &dispatch.header);
            if (result != FFX_API_RETURN_OK)
            {
                static uint32_t reported = 0;
                if (reported++ < 5)
                    Log("Frame generation dispatch failed: %u", result);
                return false;
            }
            return true;
        }

        // The frame generation's configuration of frameId: once a frame before its preparation, and with AMD's swap chain
        // again before its Present, which generates the frame from the last configuration (another frame's resets it)
        bool ConfigureGeneration(bool enabled, uint64_t frameId, ID3D12Resource* hudLess)
        {
            ffxConfigureDescFrameGeneration configure{};
            configure.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
            configure.swapChain = amdSwapChain;
            configure.frameGenerationEnabled = enabled;
            // On the game queue: the frame before the HUD is the game's again once Present returned
            configure.allowAsyncWorkloads = false;
            configure.flags = amdSwapChain ? 0u : static_cast<uint32_t>(FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY);
            if (amdSwapChain)
            {
                configure.frameGenerationCallback = GenerateCallback;
                configure.frameGenerationCallbackUserContext = this;
            }
            configure.generationRect = { 0, 0, static_cast<int32_t>(displayWidth), static_cast<int32_t>(displayHeight) };
            configure.frameID = frameId;
            if (hudLess)
                configure.HUDLessColor = ffxApiGetResourceDX12(hudLess, FFX_API_RESOURCE_STATE_COMPUTE_READ);
            swapChainHudLess = hudLess;
            if (amdSwapChain)
                swapChainEnabled = enabled;
            auto result = functions.Configure(&frameGeneration, &configure.header);
            if (result != FFX_API_RETURN_OK)
            {
                static uint32_t reported = 0;
                if (reported++ < 5)
                    Log("Frame generation configure failed: %u", result);
                return false;
            }
            return true;
        }

        // AMD's swap chain, inside its Present on the game queue: the frame between the last one and this
        static ffxReturnCode_t GenerateCallback(ffxDispatchDescFrameGeneration* params, void* user)
        {
            auto& f = *static_cast<FSR*>(user);
            params->reset = params->reset || f.swapChainReset;
            f.swapChainReset = false;
            auto cmd = static_cast<ID3D12GraphicsCommandList*>(params->commandList);
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition.pResource = f.swapChainHudLess;
            barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            if (f.swapChainHudLess)
                cmd->ResourceBarrier(1, &barrier);
            auto result = f.functions.Dispatch(&f.frameGeneration, &params->header);
            std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
            if (f.swapChainHudLess)
                cmd->ResourceBarrier(1, &barrier);
            static uint32_t reported = 0;
            if (result != FFX_API_RETURN_OK && reported++ < 5)
                Log("Frame generation dispatch from AMD's swap chain failed: %u", result);
            return result;
        }

        // AMD's frame generation swap chain on window, its frames from queue (the game queue, where it generates); null when
        // the runtime has none
        ComPtr<IDXGISwapChain4> CreateSwapChain(HWND window, DXGI_SWAP_CHAIN_DESC1& desc, IDXGIFactory* factory, ID3D12CommandQueue* queue)
        {
            DestroySwapChain();
            ffxCreateContextDescFrameGenerationSwapChainVersionDX12 version{};
            version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_DX12;
            IDXGISwapChain4* created = nullptr;
            ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 create{};
            create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12;
            create.header.pNext = &version.header;
            create.swapchain = &created;
            create.hwnd = window;
            create.desc = &desc;
            create.fullscreenDesc = nullptr;
            create.dxgiFactory = factory;
            create.gameQueue = queue;
            // A runtime refuses an API version newer than its own (3.1.6 ships with SDK 2.1 and 2.2): down to 3.1.5, the
            // first with a stable ABI
            ffxReturnCode_t result = FFX_API_RETURN_ERROR_PARAMETER;
            for (uint32_t patch = FFX_FRAMEGENERATION_SWAPCHAIN_DX12_VERSION_PATCH; patch >= 5; --patch)
            {
                version.version = FFX_FRAMEGENERATION_SWAPCHAIN_DX12_MAKE_VERSION(3, 1, patch);
                created = nullptr;
                swapChainContext = nullptr;
                result = functions.CreateContext(&swapChainContext, &create.header, nullptr);
                if (result == FFX_API_RETURN_OK && created)
                {
                    Log("AMD's frame generation swap chain, API version 3.1.%u", patch);
                    break;
                }
                // Only a refused version is worth another try
                if (result != FFX_API_RETURN_ERROR_PARAMETER)
                    break;
            }
            ComPtr<IDXGISwapChain4> swapChain;
            if (result != FFX_API_RETURN_OK || !created)
            {
                Log("AMD's frame generation swap chain could not be made: %u", result);
                swapChainContext = nullptr;
                return swapChain;
            }
            // The context keeps a reference of its own
            swapChain.Attach(created);
            amdSwapChain = created;
            return swapChain;
        }

        // The next frame it generates has nothing before it to interpolate from
        void SetSwapChainReset(bool reset)
        {
            swapChainReset = reset;
        }

        // Its presents done, before what they read goes
        void WaitForPresents()
        {
            if (!swapChainContext)
                return;
            ffxDispatchDescFrameGenerationSwapChainWaitForPresentsDX12 wait{};
            wait.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12;
            functions.Dispatch(&swapChainContext, &wait.header);
        }

        // The swap chain keeps the frame generation's context for its callback: told to generate nothing before that goes
        void StopSwapChainGeneration()
        {
            if (!amdSwapChain || !frameGeneration)
                return;
            ffxConfigureDescFrameGeneration configure{};
            configure.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
            configure.swapChain = amdSwapChain;
            configure.frameGenerationEnabled = false;
            configure.generationRect = { 0, 0, static_cast<int32_t>(displayWidth), static_cast<int32_t>(displayHeight) };
            functions.Configure(&frameGeneration, &configure.header);
            WaitForPresents();
            swapChainHudLess = nullptr;
            swapChainEnabled = false;
        }

        // After the Display let its reference go
        void DestroySwapChain()
        {
            if (swapChainContext)
                functions.DestroyContext(&swapChainContext, nullptr);
            swapChainContext = nullptr;
            amdSwapChain = nullptr;
            swapChainHudLess = nullptr;
        }

        void ReleaseFrameGeneration()
        {
            StopSwapChainGeneration();
            if (frameGeneration)
                functions.DestroyContext(&frameGeneration, nullptr);
            frameGeneration = nullptr;
        }

        void Shutdown()
        {
            ReleaseFrameGeneration();
            DestroySwapChain();
            Release();
            if (module)
                FreeLibrary(module);
            module = nullptr;
        }
    };

    // -----------------------------------------------------------------------------------------------
    // Presentation (ConfigureFlags::HelperPresent)
    //
    // A child window of this process over the game's window, made on a thread of its own that pumps its messages: a
    // window in another process's window tree that leaves them unanswered holds that process up. It takes no input:
    // disabled, it is passed over by the hit testing, so the game's window keeps the mouse and the keyboard (as the
    // swap chains of Chromium's GPU process over the browser's window). The game hides it when it presents a frame itself.
    //
    // A flip model swap chain on it, on a queue of its own, presents from a thread of its own, so neither the requests nor
    // the game wait for it: per frame the generated frame when there is one, and PresentDelay of the frame time after it
    // the rendered one, sooner when the next frame comes first. Its frame latency waitable object paces the copies.
    //
    // With AmdPacing and the frame generation, AMD's frame generation swap chain instead, presented on the request's
    // thread: it generates the frame in its Present on the game queue (the direct queue, after the frame's preparation and
    // before the next one's) and paces both frames on its own threads; its Present holds the next request back.

    class Display
    {
        HANDLE windowThread = nullptr;
        HANDLE ready = nullptr;
        HWND parent = nullptr;

        FSR* amd = nullptr;                     // AMD's swap chain, made by it
        ID3D12CommandQueue* gameQueue = nullptr; // with it: where the frames are copied and generated

        static constexpr uint32_t BufferCount = 3;
        std::array<ComPtr<ID3D12Resource>, BufferCount> buffers;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        bool tearing = false;
        HANDLE latency = nullptr;

        // The present thread's queue (the swap chain's), command lists and fence
        ID3D12Device* device = nullptr;
        ComPtr<ID3D12CommandQueue> queue;
        static constexpr uint32_t Lists = 4;
        std::array<ComPtr<ID3D12CommandAllocator>, Lists> allocators;
        std::array<uint64_t, Lists> allocatorValues{};
        uint32_t allocatorIndex = 0;
        ComPtr<ID3D12GraphicsCommandList> list;
        ComPtr<ID3D12Fence> fence;
        uint64_t fenceValue = 0;
        HANDLE fenceEvent = nullptr;

        // What a frame presents from, set while the textures exist
        ID3D12Resource* presentTexture = nullptr;
        ID3D12Resource* generatedTexture = nullptr;
        ID3D12Fence* inputFence = nullptr;
        ID3D12Fence* presentFence = nullptr;
        ID3D12Fence* generatedFence = nullptr;

    public:
        struct Job
        {
            uint64_t inputValue = 0;        // the game's copies into Present and HudLess, on the input fence
            uint64_t presentValue = 0;      // on the present fence once both are free
            uint64_t generatedValue = 0;    // Generate of the frame on generatedFence, 0 without
            double preparedAt = 0.0;
            bool reset = false;
            bool showGenerated = false;     // the generated frame is shown first
            uint32_t syncInterval = 1;
            float delay = 0.5f;
            LARGE_INTEGER arrived{};        // when the game asked, for the frame time
        };

    private:
        std::thread thread;
        std::mutex mutex;
        std::condition_variable changed;
        std::deque<Job> jobs;
        bool stopping = false;
        bool busy = false;
        bool hidden = false;                // Hide: the game presents itself, until the next job

        // Pacing, the present thread's
        double frameMs = 0.0;               // smoothed time between two frames' jobs
        CpuInterval untilShow;
        LARGE_INTEGER lastJob{};
        LARGE_INTEGER frequency{};

        // Logged every 300 frames
        struct Stats
        {
            uint32_t frames = 0, generated = 0, cut = 0, failures = 0, amdGenerated = 0;
            double presentMs = 0.0, presentMax = 0.0, latencyMs = 0.0, gapMs = 0.0, aimMs = 0.0;
        } stats;

        static LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
        {
            switch (message)
            {
            case WM_NCHITTEST: return HTTRANSPARENT;
            case WM_ERASEBKGND: return 1;
            case WM_DESTROY: PostQuitMessage(0); return 0;
            default: return DefWindowProcW(hwnd, message, wParam, lParam);
            }
        }

        static DWORD WINAPI WindowThread(void* parameter)
        {
            auto& d = *static_cast<Display*>(parameter);
            WNDCLASSEXW windowClass{ sizeof(windowClass) };
            windowClass.lpfnWndProc = WindowProc;
            windowClass.hInstance = GetModuleHandleW(nullptr);
            windowClass.lpszClassName = L"GTAIV.EFLC.FusionFix.Present";
            RegisterClassExW(&windowClass);

            RECT client{};
            GetClientRect(d.parent, &client);
            d.window = CreateWindowExW(WS_EX_NOPARENTNOTIFY | WS_EX_TRANSPARENT | WS_EX_NOREDIRECTIONBITMAP, windowClass.lpszClassName, L"",
                WS_CHILD | WS_DISABLED | WS_CLIPSIBLINGS, 0, 0, std::max<LONG>(client.right, 1), std::max<LONG>(client.bottom, 1), d.parent, nullptr,
                windowClass.hInstance, nullptr);
            if (!d.window)
                Log("Present: the child window could not be made: error %lu", GetLastError());
            SetEvent(d.ready);
            if (!d.window)
                return 1;

            MSG message;
            while (GetMessageW(&message, nullptr, 0, 0) > 0)
            {
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
            return 0;
        }

        double Now() { return ClockMs(); }

        void WaitLocal(uint64_t value, DWORD timeout)
        {
            if (!value) return;
            if (fence->GetCompletedValue() < value)
                RequireGpu(SUCCEEDED(fence->SetEventOnCompletion(value, fenceEvent)) &&
                    WaitForSingleObject(fenceEvent, timeout) == WAIT_OBJECT_0, "present fence");
            const auto done = fence->GetCompletedValue();
            RequireGpu(done != UINT64_MAX && done >= value, "present completion");
        }

        // The window follows the size of the game's window's client area; the swap chain stretches into it
        void FollowParent()
        {
            RECT client{}, own{};
            if (!GetClientRect(parent, &client) || !GetClientRect(window, &own))
                return;
            if (client.right != own.right || client.bottom != own.bottom)
                SetWindowPos(window, nullptr, 0, 0, std::max<LONG>(client.right, 1), std::max<LONG>(client.bottom, 1),
                    SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
        }

        // source into the next back buffer once waitFence reaches waitValue, then presented; signalFence reaches
        // signalValue after the copy. Returns the value of the own fence the copy is done at.
        uint64_t Show(ID3D12Resource* source, ID3D12Fence* waitFence, uint64_t waitValue, ID3D12Fence* signalFence, uint64_t signalValue, uint32_t syncInterval)
        {
            if (latency)
            {
                auto start = Now();
                WaitForSingleObjectEx(latency, 100, TRUE);
                stats.latencyMs += Now() - start;
            }
            allocatorIndex = (allocatorIndex + 1) % Lists;
            WaitLocal(allocatorValues[allocatorIndex], 1000);
            RequireGpu(SUCCEEDED(allocators[allocatorIndex]->Reset()) &&
                SUCCEEDED(list->Reset(allocators[allocatorIndex].Get(), nullptr)), "present allocator");

            auto back = buffers[swapChain->GetCurrentBackBufferIndex()].Get();
            D3D12_RESOURCE_BARRIER barriers[2]{};
            for (auto& barrier : barriers)
            {
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            }
            barriers[0].Transition.pResource = back;
            barriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
            barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            barriers[1].Transition.pResource = source;
            barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
            barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            list->ResourceBarrier(2, barriers);
            list->CopyResource(back, source);
            for (auto& barrier : barriers)
                std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
            list->ResourceBarrier(2, barriers);
            RequireGpu(SUCCEEDED(list->Close()), "queue submission");

            auto q = amd ? gameQueue : queue.Get();
            RequireGpu(SUCCEEDED(q->Wait(waitFence, waitValue)), "queue submission");
            ID3D12CommandList* lists[] = { list.Get() };
            q->ExecuteCommandLists(1, lists);
            // AMD's swap chain still reads the frame before the HUD in its Present
            if (signalFence && !amd)
                RequireGpu(SUCCEEDED(q->Signal(signalFence, signalValue)), "queue submission");
            RequireGpu(SUCCEEDED(q->Signal(fence.Get(), ++fenceValue)), "queue submission");
            allocatorValues[allocatorIndex] = fenceValue;
            auto copied = fenceValue;

            auto start = Now();
            auto hr = swapChain->Present(syncInterval, syncInterval == 0 && tearing ? DXGI_PRESENT_ALLOW_TEARING : 0);
            if (signalFence && amd)
                RequireGpu(SUCCEEDED(q->Signal(signalFence, signalValue)), "queue submission");
            auto ms = Now() - start;
            stats.presentMs += ms;
            stats.presentMax = std::max(stats.presentMax, ms);
            if (FAILED(hr) && stats.failures++ < 5)
                Log("Present failed: 0x%08X", static_cast<uint32_t>(hr));
            // Shown with its first frame, and again after Hide with the next Present: not by one queued before Hide
            if (SUCCEEDED(hr))
            {
                std::lock_guard lock(mutex);
                if (!hidden && !IsWindowVisible(window))
                    ShowWindowAsync(window, SW_SHOWNA);
            }
            return copied;
        }

        void Process(const Job& job)
        {
            // Without a swap chain the textures are let go all the same, or the game waits for them
            if (!swapChain || !presentTexture)
            {
                RequireGpu(SUCCEEDED(queue->Wait(inputFence, job.inputValue)), "queue submission");
                if (job.generatedValue)
                    RequireGpu(SUCCEEDED(queue->Wait(generatedFence, job.generatedValue)), "queue submission");
                RequireGpu(SUCCEEDED(queue->Signal(presentFence, job.presentValue)), "queue submission");
                return;
            }
            FollowParent();

            if (job.reset) frameMs = 0.0;
            else if (lastJob.QuadPart)
            {
                auto frame = static_cast<double>(job.arrived.QuadPart - lastJob.QuadPart) * 1000.0 / static_cast<double>(frequency.QuadPart);
                if (frame > 0.0 && frame < 250.0)
                    frameMs = frameMs > 0.0 ? frameMs + (frame - frameMs) * 0.1 : frame;
                else frameMs = 0.0;
            }
            lastJob = job.arrived;

            untilShow.Record("Prepare to display processing", job.preparedAt);
            if (job.showGenerated && generatedTexture && frameMs > 0.0)
            {
                auto copied = Show(generatedTexture, generatedFence, job.generatedValue, nullptr, 0, job.syncInterval);
                // From when the generated frame reached the swap chain, cut short by the next frame
                WaitLocal(copied, 2000);
                auto shownAt = Now();
                auto aim = std::clamp(frameMs * job.delay, 0.0, 50.0);
                bool cut = false;
                {
                    std::unique_lock lock(mutex);
                    auto remaining = aim - (Now() - shownAt);
                    if (remaining > 1.5)
                        cut = changed.wait_for(lock, std::chrono::microseconds(static_cast<int64_t>((remaining - 1.0) * 1000.0)),
                            [&] { return stopping || !jobs.empty(); });
                }
                // The last millisecond spun, the sleep is coarser
                while (!cut && Now() - shownAt < aim)
                {
                    std::lock_guard lock(mutex);
                    cut = stopping || !jobs.empty();
                }
                ++stats.generated;
                stats.cut += cut;
                stats.gapMs += Now() - shownAt;
                stats.aimMs += aim;
                // The rendered frame after the generated one's copy, which waited for Generate
                Show(presentTexture, fence.Get(), copied, presentFence, job.presentValue, job.syncInterval);
            }
            else
            {
                // The generation, when it ran, still read Present and HudLess
                if (job.generatedValue)
                    RequireGpu(SUCCEEDED(queue->Wait(generatedFence, job.generatedValue)), "queue submission");
                Show(presentTexture, inputFence, job.inputValue, presentFence, job.presentValue, job.syncInterval);
            }

            if (++stats.frames >= 300)
            {
                auto& s = stats;
                Log("Present over %u frames (%.2f ms each, sync interval %u): %u generated frames shown, the rendered one %.2f ms after them "
                    "(aimed at %.2f, %u cut short by the next frame); Present %.3f ms of the CPU on average (%.3f at most), "
                    "the latency wait %.3f ms", s.frames, frameMs, job.syncInterval, s.generated, s.generated ? s.gapMs / s.generated : 0.0,
                    s.generated ? s.aimMs / s.generated : 0.0, s.cut, s.presentMs / (s.frames + s.generated), s.presentMax,
                    s.latencyMs / (s.frames + s.generated));
                auto failures = s.failures;
                s = {};
                s.failures = failures;
            }
        }

    public:
        // AmdPacing: the frame shown on the calling thread, generated before it by the swap chain when generated is set
        void ShowAmd(const Job& job, bool generated)
        {
            if (!swapChain || !presentTexture)
            {
                RequireGpu(SUCCEEDED(gameQueue->Wait(inputFence, job.inputValue)), "queue submission");
                RequireGpu(SUCCEEDED(gameQueue->Signal(presentFence, job.presentValue)), "queue submission");
                return;
            }
            FollowParent();
            untilShow.Record("Prepare to AMD display processing", job.preparedAt);
            Show(presentTexture, inputFence, job.inputValue, presentFence, job.presentValue, job.syncInterval);
            stats.amdGenerated += generated;
            if (++stats.frames >= 300)
            {
                auto& s = stats;
                Log("Present over %u frames through AMD's swap chain (sync interval %u): %u with a generated frame before them; "
                    "Present %.3f ms of the CPU on average (%.3f at most)", s.frames, job.syncInterval, s.amdGenerated,
                    s.presentMs / s.frames, s.presentMax);
                auto failures = s.failures;
                s = {};
                s.failures = failures;
            }
        }

        bool AmdPacing() const
        {
            return amd != nullptr;
        }

    private:
        void Run()
        {
            while (true)
            {
                Job job;
                {
                    std::unique_lock lock(mutex);
                    changed.wait(lock, [&] { return stopping || !jobs.empty(); });
                    if (jobs.empty())
                        return;
                    job = jobs.front();
                    jobs.pop_front();
                    busy = true;
                }
                Process(job);
                {
                    std::lock_guard lock(mutex);
                    busy = false;
                }
                changed.notify_all();
            }
        }

        bool CreateQueue(ID3D12Device* d3d)
        {
            device = d3d;
            QueryPerformanceFrequency(&frequency);
            D3D12_COMMAND_QUEUE_DESC queueDesc{};
            queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            if (FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue))))
                return false;
            for (auto& allocator : allocators)
                if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))))
                    return false;
            if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[0].Get(), nullptr, IID_PPV_ARGS(&list))))
                return false;
            if (FAILED(list->Close())) return false;
            if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
                return false;
            fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            thread = std::thread([this] { Run(); });
            return fenceEvent != nullptr;
        }

        void ReleaseSwapChain()
        {
            for (auto& buffer : buffers)
                buffer.Reset();
            if (latency)
                CloseHandle(latency);
            latency = nullptr;
            swapChain.Reset();
            if (amd)
                amd->DestroySwapChain();
            amd = nullptr;
            gameQueue = nullptr;
            width = height = 0;
            format = DXGI_FORMAT_UNKNOWN;
        }

    public:
        HWND window = nullptr;
        ComPtr<IDXGISwapChain3> swapChain;
        uint32_t width = 0;
        uint32_t height = 0;

        // The window over the game's, made once, and a swap chain of the size and format of Present. Drained, GPU idle.
        // With amdSwapChain AMD's frame generation swap chain, its frames from directQueue.
        bool Configure(ComPtr<IDXGIFactory4>& factory, ID3D12Device* d3d, HWND gameWindow, uint32_t w, uint32_t h, DXGI_FORMAT f, bool hdr,
            FSR* amdSwapChain = nullptr, ID3D12CommandQueue* directQueue = nullptr)
        {
            if (window && parent != gameWindow)
                Release();
            if (!queue && !CreateQueue(d3d))
            {
                Log("Present: the queue could not be made");
                return false;
            }
            if (!window)
            {
                if (!gameWindow || !IsWindow(gameWindow))
                {
                    Log("Present: the game's window %p is not a window", gameWindow);
                    return false;
                }
                parent = gameWindow;
                ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                windowThread = CreateThread(nullptr, 0, WindowThread, this, 0, nullptr);
                if (!windowThread || WaitForSingleObject(ready, 5000) != WAIT_OBJECT_0 || !window)
                {
                    Release();
                    return false;
                }
                Log("Present: child window %p over the game's window %p", window, parent);
            }
            if (swapChain && width == w && height == h && format == f && amd == amdSwapChain)
                return true;
            ReleaseSwapChain();

            ComPtr<IDXGIFactory5> factory5;
            BOOL allowTearing = FALSE;
            tearing = SUCCEEDED(factory.As(&factory5)) &&
                SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allowTearing, sizeof(allowTearing))) && allowTearing;

            DXGI_SWAP_CHAIN_DESC1 desc{};
            desc.Width = w;
            desc.Height = h;
            desc.Format = f;
            desc.SampleDesc.Count = 1;
            desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            desc.BufferCount = BufferCount;
            desc.Scaling = DXGI_SCALING_STRETCH;
            desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
            desc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT | (tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
            if (amdSwapChain)
            {
                // Its Present waits for its buffers itself, and it allows tearing where it can
                auto created = amdSwapChain->CreateSwapChain(window, desc, factory.Get(), directQueue);
                if (!created)
                    return false;
                amd = amdSwapChain;
                gameQueue = directQueue;
                if (FAILED(created.As(&swapChain)))
                {
                    created.Reset();
                    ReleaseSwapChain();
                    return false;
                }
            }
            else
            {
                ComPtr<IDXGISwapChain1> swapChain1;
                auto hr = factory->CreateSwapChainForHwnd(queue.Get(), window, &desc, nullptr, nullptr, &swapChain1);
                if (FAILED(hr) || FAILED(swapChain1.As(&swapChain)))
                {
                    Log("Present: the swap chain could not be made (0x%08X) at %ux%u, format %d", static_cast<uint32_t>(hr), w, h, int(f));
                    ReleaseSwapChain();
                    return false;
                }
            }
            factory->MakeWindowAssociation(window, DXGI_MWA_NO_WINDOW_CHANGES | DXGI_MWA_NO_ALT_ENTER);
            if (hdr && FAILED(swapChain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709)))
                Log("Present: scRGB could not be set on the swap chain");
            if (!amd)
            {
                // Two frames queued: the generated and the rendered one
                swapChain->SetMaximumFrameLatency(2);
                latency = swapChain->GetFrameLatencyWaitableObject();
            }
            for (uint32_t i = 0; i < BufferCount; ++i)
            {
                if (FAILED(swapChain->GetBuffer(i, IID_PPV_ARGS(&buffers[i]))))
                {
                    ReleaseSwapChain();
                    return false;
                }
            }
            width = w;
            height = h;
            format = f;
            Log("Present: %sswap chain %ux%u, format %d%s%s", amd ? "AMD's frame generation " : "", w, h, int(f), hdr ? ", scRGB" : "",
                tearing ? ", tearing allowed" : "");
            return true;
        }

        // The textures and fences the frames come with, while they exist; null ones at release
        void Bind(ID3D12Resource* present, ID3D12Resource* generated, ID3D12Fence* input, ID3D12Fence* presentDone, ID3D12Fence* generatedDone)
        {
            presentTexture = present;
            generatedTexture = generated;
            inputFence = input;
            presentFence = presentDone;
            generatedFence = generatedDone;
        }

        bool Ready() const
        {
            return queue && presentFence && inputFence;
        }

        void Post(Job job)
        {
            QueryPerformanceCounter(&job.arrived);
            {
                std::lock_guard lock(mutex);
                jobs.push_back(job);
                hidden = false;
            }
            changed.notify_all();
        }

        // Every job presented and the queue idle, before what they use goes
        void Drain()
        {
            if (!queue)
                return;
            {
                std::unique_lock lock(mutex);
                RequireGpu(changed.wait_for(lock, std::chrono::seconds(2), [&] { return jobs.empty() && !busy; }), "present drain");
            }
            if (amd)
                amd->WaitForPresents();
            RequireGpu(SUCCEEDED((amd ? gameQueue : queue.Get())->Signal(fence.Get(), ++fenceValue)), "queue submission");
            WaitLocal(fenceValue, 2000);
        }

        void Release()
        {
            Drain();
            Bind(nullptr, nullptr, nullptr, nullptr, nullptr);
            if (thread.joinable())
            {
                {
                    std::lock_guard lock(mutex);
                    stopping = true;
                }
                changed.notify_all();
                thread.join();
            }
            ReleaseSwapChain();
            if (window)
                PostMessageW(window, WM_CLOSE, 0, 0);
            if (windowThread)
            {
                WaitForSingleObject(windowThread, 2000);
                CloseHandle(windowThread);
            }
            if (ready)
                CloseHandle(ready);
            windowThread = ready = nullptr;
            window = nullptr;
            parent = nullptr;
        }

        // The game presents itself (Hide): the window's show and hide messages are posted in this order under the lock
        void Hide()
        {
            std::lock_guard lock(mutex);
            hidden = true;
            if (window)
                ShowWindowAsync(window, SW_HIDE);
        }

        // Without the presentation: drained, hidden, its swap chain released
        void Stop()
        {
            Drain();
            Bind(nullptr, nullptr, nullptr, nullptr, nullptr);
            if (window)
                ShowWindowAsync(window, SW_HIDE);
            ReleaseSwapChain();
        }
    };

    // -----------------------------------------------------------------------------------------------

    #include "scenereplay.inl"

    class Helper
    {
        Connection connection;
        Device device;
        UpscaleInputs inputs;
        GtaIV::SceneSource gameScene;
        RenderScene::Recorder recorder;
        uint32_t capturedEpoch = 0;
        RenderScene::DX12::Renderer<Device::Frames> renderer;
        bool previousIndependent = false;
        uint32_t previousSceneView = 0;
        bool rayTracingFailed = false;
        DLSS dlss;
        FSR fsr;
        Display display;
        Protocol::Backend backend = Protocol::Backend::None;
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t outputWidth = 0;
        uint32_t outputHeight = 0;
        uint32_t flags = 0;
        uint32_t maxWidth = 0, maxHeight = 0;
        bool dynamicResolution = false;
        bool logFirstDxrEvaluate = false;
        enum class DxrStartup { Compiling, FirstGather, Ready };
        DxrStartup dxrStartup = DxrStartup::Ready;
        ULONGLONG nextCameraProgress = 0;

        bool Duplicate(HANDLE source, uint64_t& target)
        {
            HANDLE duplicate = nullptr;
            if (!source || !DuplicateHandle(GetCurrentProcess(), source, connection.game, &duplicate, 0, FALSE, DUPLICATE_SAME_ACCESS))
            {
                Log("Handle %p could not be duplicated into the game: error %lu", source, GetLastError());
                return false;
            }
            target = reinterpret_cast<uint64_t>(duplicate);
            return true;
        }

        // Wine: the game's timeline semaphores, duplicated into this process, as the shared fences. Without them GameFence
        // is cleared in the answer and both sides wait on the CPU.
        void OpenGameFence()
        {
            auto& shared = *connection.shared;
            HANDLE handles[] = { reinterpret_cast<HANDLE>(shared.InputFenceHandle), reinterpret_cast<HANDLE>(shared.OutputFenceHandle) };
            shared.InputFenceHandle = shared.OutputFenceHandle = 0;
            ComPtr<ID3D12Fence> fences[2];
            HRESULT hr = S_OK;
            for (int i = 0; i < 2; ++i)
            {
                if ((flags & Protocol::ConfigureFlags::GameFence) && SUCCEEDED(hr))
                    hr = handles[i] ? device.device->OpenSharedHandle(handles[i], IID_PPV_ARGS(&fences[i])) : E_INVALIDARG;
                if (handles[i])
                    CloseHandle(handles[i]);
            }
            if (!(flags & Protocol::ConfigureFlags::GameFence))
                return;

            if (SUCCEEDED(hr) && fences[0] && fences[1])
            {
                device.inputFence = fences[0];
                device.outputFence = fences[1];
                Log("The game's semaphores are the shared fences");
            }
            else
            {
                flags &= ~Protocol::ConfigureFlags::GameFence;
                Log("The game's semaphores could not be opened (0x%08X): waiting on the CPU", static_cast<uint32_t>(hr));
            }
            shared.Flags = flags;
        }

        bool Configure()
        {
            auto& shared = *connection.shared;

            // The GPU first: the contexts go before the textures, and nothing may still run with them, the frames waiting to
            // be presented included. AMD's swap chain is told first to generate nothing: it keeps the context.
            fsr.StopSwapChainGeneration();
            display.Drain();
            display.Bind(nullptr, nullptr, nullptr, nullptr, nullptr);
            RequireGpu(device.Flush(), "queue drain");
            dlss.Release();
            fsr.Release();
            fsr.ReleaseFrameGeneration();
            inputs = {};
            renderer.InvalidateHistory();
            device.ReleaseTextures();
            backend = Protocol::Backend::None;

            width = shared.Width;
            height = shared.Height;
            flags = shared.Flags;
            preparedFrame = false;
            OpenGameFence();
            const auto releaseUnusedRayTracing = [&]
            {
                if (!(flags & Protocol::ConfigureFlags::RayTracingScene))
                {
                    renderer.Release();
                    recorder.Stop();
                    gameScene.Reset();
                    rayTracingFailed = false;
                }
                else if (!(flags & Protocol::ConfigureFlags::RayTracingReflections))
                    renderer.ReleasePasses();
            };
            releaseUnusedRayTracing();
            outputWidth = shared.OutputWidth ? shared.OutputWidth : width;
            outputHeight = shared.OutputHeight ? shared.OutputHeight : height;
            // Dynamic resolution is FSR's: the inputs and the contexts are made for the largest render size and each
            // frame reads its top-left part. DLSS is created for one render size, so the flag is cleared for it.
            dynamicResolution = (flags & Protocol::ConfigureFlags::DynamicResolution) != 0 && shared.ConfigureBackend == Protocol::Backend::FSR;
            if (!dynamicResolution)
                flags &= ~Protocol::ConfigureFlags::DynamicResolution;
            maxWidth = dynamicResolution && shared.MaxWidth >= width ? shared.MaxWidth : width;
            maxHeight = dynamicResolution && shared.MaxHeight >= height ? shared.MaxHeight : height;
            shared.Flags = flags;
            const bool native = shared.ConfigureBackend == Protocol::Backend::Native;
            const char* backendName = native ? "Native DXR" : shared.ConfigureBackend == Protocol::Backend::DLSS ? "DLSS" : "FSR";
            if (native && (!shared.DXRAvailable || width != outputWidth || height != outputHeight))
                return false;
            Log("Configure %s at %ux%u -> %ux%u%s%s", backendName, width, height,
                outputWidth, outputHeight, (flags & Protocol::ConfigureFlags::Wine) ? ", Wine" : "",
                dynamicResolution ? ", dynamic resolution" : "");
            if (width == 0 || height == 0 || outputWidth > 16384 || outputHeight > 16384 || outputWidth < maxWidth || outputHeight < maxHeight ||
                maxWidth > 16384 || maxHeight > 16384)
                return false;
            device.wine = (flags & Protocol::ConfigureFlags::Wine) != 0;
            device.cpuSync = device.wine && !(flags & Protocol::ConfigureFlags::GameFence);

            using T = Protocol::Texture;
            if (!device.CreateTexture(T::Color, maxWidth, maxHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, false) ||
                !device.CreateTexture(T::Depth, maxWidth, maxHeight, DXGI_FORMAT_R32_FLOAT, false) ||
                !device.CreateTexture(T::Motion, maxWidth, maxHeight, DXGI_FORMAT_R16G16_FLOAT, false) ||
                !device.CreateTexture(T::Reactive, maxWidth, maxHeight, DXGI_FORMAT_R16_FLOAT, false) ||
                !device.CreateTexture(T::Output, outputWidth, outputHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, true) ||
                (!device.wine && !device.CreateSharedFences()))
            {
                connection.Message("Shared textures could not be created");
                return false;
            }
            if (flags & Protocol::ConfigureFlags::RayTracingReflections)
            {
                const uint32_t ssrW = (std::max)(maxWidth / 2, 1u);
                const uint32_t ssrH = (std::max)(maxHeight / 2, 1u);
                if (!device.CreateTexture(T::RtNormal, maxWidth, maxHeight, DXGI_FORMAT_B8G8R8A8_UNORM, false) ||
                    !device.CreateTexture(T::RtSpecular, maxWidth, maxHeight, DXGI_FORMAT_B8G8R8A8_UNORM, false) ||
                    !device.CreateTexture(T::RtReflection, maxWidth, maxHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, true) ||
                    !device.CreateTexture(T::RtSsr, ssrW, ssrH, DXGI_FORMAT_R16G16B16A16_FLOAT, false))
                {
                    Log("DXR reflection shared textures could not be created at %ux%u", maxWidth, maxHeight);
                    device.ReleaseTexture(T::RtNormal);
                    device.ReleaseTexture(T::RtSpecular);
                    device.ReleaseTexture(T::RtReflection);
                    device.ReleaseTexture(T::RtSsr);
                    flags &= ~Protocol::ConfigureFlags::RayTracingReflections;
                    shared.Flags = flags;
                    releaseUnusedRayTracing();
                    if (native)
                    {
                        connection.Message("Native DXR targets could not be allocated");
                        return false;
                    }
                }
                else
                {
                    if (!device.CreateTexture(T::RtEnvironment, Protocol::EnvironmentSide, Protocol::EnvironmentSide,
                        DXGI_FORMAT_R16G16B16A16_FLOAT, false))
                    {
                        device.ReleaseTexture(T::RtEnvironment);
                        Log("DXR environment unavailable, keeping full reflection rays");
                    }
                    if (!device.CreateTexture(T::RtMaterial, maxWidth, maxHeight, DXGI_FORMAT_R16_FLOAT, false))
                    {
                        device.ReleaseTexture(T::RtMaterial);
                        Log("DXR material IDs unavailable, keeping the base roughness");
                    }
                    if ((flags & Protocol::ConfigureFlags::RayTracingWater) &&
                        !device.CreateTexture(T::RtWater, maxWidth, maxHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, false))
                    {
                        device.ReleaseTexture(T::RtWater);
                        Log("DXR water guide unavailable, keeping the game's water and SSR");
                    }
                    if ((flags & Protocol::ConfigureFlags::RayTracingDiffuse) &&
                        !device.CreateTexture(T::RtDiffuse, maxWidth, maxHeight, DXGI_FORMAT_B8G8R8A8_UNORM, false))
                    {
                        device.ReleaseTexture(T::RtDiffuse);
                        Log("DXR diffuse texture unavailable, using HDR tint");
                    }
                    if (!device.CreateTexture(T::RtGlassReflection, ssrW, ssrH, DXGI_FORMAT_R16G16B16A16_FLOAT, true))
                    {
                        device.ReleaseTexture(T::RtGlassReflection);
                        Log("DXR storefront reflection texture could not be created at %ux%u", ssrW, ssrH);
                    }
                    if (!device.CreateTexture(T::RtGlassSceneColor, maxWidth, maxHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, false))
                    {
                        device.ReleaseTexture(T::RtGlassSceneColor);
                        Log("DXR pre-fog scene colour texture could not be created at %ux%u", maxWidth, maxHeight);
                    }
                    if (!device.CreateTexture(T::RtHudOverlay, maxWidth, maxHeight, DXGI_FORMAT_B8G8R8A8_UNORM, false))
                    {
                        device.ReleaseTexture(T::RtHudOverlay);
                        Log("DXR HUD overlay texture could not be created at %ux%u", maxWidth, maxHeight);
                    }
                }
            }
            if (!inputs.Init(device, maxWidth, maxHeight, !native && (flags & Protocol::ConfigureFlags::EnhancedInputs) != 0))
            {
                connection.Message("Could not create the spatial fallback pipeline");
                return false;
            }
            bool created = native;
            if (shared.ConfigureBackend == Protocol::Backend::DLSS && dlss.available)
            {
                auto cmd = device.BeginImmediate();
                created = dlss.Create(cmd, width, height, outputWidth, outputHeight, shared.DLSSPreset);
                created = device.SubmitImmediate() && created;
            }
            else if (shared.ConfigureBackend == Protocol::Backend::FSR && fsr.available)
            {
                created = fsr.Create(maxWidth, maxHeight, outputWidth, outputHeight, dynamicResolution);
            }

            if (!created)
            {
                connection.Message("The upscaler could not be created at %ux%u -> %ux%u", width, height, outputWidth, outputHeight);
                return false;
            }

            // Frame generation, with either upscaler. Without it the upscaler works on, and the flag is cleared.
            if (flags & Protocol::ConfigureFlags::FrameGeneration)
            {
                bool hdr = (flags & Protocol::ConfigureFlags::HighDynamicRange) != 0;
                // The frames as the back buffer has them, 8 bits without HDR, if the frame generation can write them
                if ((flags & Protocol::ConfigureFlags::EightBitFrames) && (hdr || !device.CanWrite(DXGI_FORMAT_B8G8R8A8_UNORM)))
                {
                    Log("B8G8R8A8_UNORM can't be written by a shader on this GPU: the frame generation's textures stay 16-bit float");
                    flags &= ~Protocol::ConfigureFlags::EightBitFrames;
                    shared.Flags = flags;
                }
                bool eightBit = (flags & Protocol::ConfigureFlags::EightBitFrames) != 0;
                if ((flags & Protocol::ConfigureFlags::AsyncGeneration) && !device.compute.queue)
                {
                    flags &= ~Protocol::ConfigureFlags::AsyncGeneration;
                    shared.Flags = flags;
                }
                auto format = eightBit ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R16G16B16A16_FLOAT;
                bool generation = fsr.CreateFrameGeneration(maxWidth, maxHeight, outputWidth, outputHeight, hdr, eightBit) &&
                    device.CreateTexture(T::Present, outputWidth, outputHeight, format, false) &&
                    device.CreateTexture(T::Generated, outputWidth, outputHeight, format, true) &&
                    device.CreateTexture(T::HudLess, outputWidth, outputHeight, format, false);
                if (!generation)
                {
                    Log("Frame generation could not be set up at %ux%u -> %ux%u", width, height, outputWidth, outputHeight);
                    fsr.ReleaseFrameGeneration();
                    device.ReleaseTexture(T::Present);
                    device.ReleaseTexture(T::Generated);
                    device.ReleaseTexture(T::HudLess);
                    flags &= ~(Protocol::ConfigureFlags::FrameGeneration | Protocol::ConfigureFlags::EightBitFrames | Protocol::ConfigureFlags::AsyncGeneration);
                    shared.Flags = flags;
                }
            }

            // Presentation by the helper, the frame generation's frames too, whose Present it shares. Not under Wine, nor with
            // 16-bit frames without HDR (the frame generation could not write 8 bits): sRGB encoded, a 16-bit swap chain would
            // show them as linear.
            if (flags & Protocol::ConfigureFlags::HelperPresent)
            {
                bool hdr = (flags & Protocol::ConfigureFlags::HighDynamicRange) != 0;
                bool generation = fsr.HasFrameGeneration();
                bool eightBit = generation ? (flags & Protocol::ConfigureFlags::EightBitFrames) != 0 : !hdr;
                auto format = eightBit ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R16G16B16A16_FLOAT;
                // AMD's swap chain only with its frame generation; ours where it can't be made
                bool amd = generation && (flags & Protocol::ConfigureFlags::AmdPacing);
                auto window = reinterpret_cast<HWND>(shared.PresentWindow);
                bool presenting = !device.wine && (hdr || eightBit) &&
                    (generation || device.CreateTexture(T::Present, outputWidth, outputHeight, format, false)) &&
                    device.CreateSharedFence(device.presentFence, device.presentFenceHandle);
                if (presenting && amd && !display.Configure(device.factory, device.device.Get(), window, outputWidth, outputHeight, format, hdr,
                    &fsr, device.queue.Get()))
                {
                    Log("Presentation through AMD's swap chain could not be set up: the helper paces the frames itself");
                    amd = false;
                }
                if (presenting && !amd)
                    presenting = display.Configure(device.factory, device.device.Get(), window, outputWidth, outputHeight, format, hdr);
                if (!amd)
                    flags &= ~Protocol::ConfigureFlags::AmdPacing;
                if (presenting)
                {
                    display.Bind(device.Texture(T::Present), generation ? device.Texture(T::Generated) : nullptr, device.inputFence.Get(),
                        device.presentFence.Get(), device.generatedFence.Get());
                    // The game's textures for Present are the back buffer's A8R8G8B8 without HDR
                    if (eightBit)
                        flags |= Protocol::ConfigureFlags::EightBitFrames;
                }
                else
                {
                    Log("Presentation could not be set up at %ux%u: the game presents", outputWidth, outputHeight);
                    if (!generation)
                        device.ReleaseTexture(T::Present);
                    device.presentFence.Reset();
                    if (device.presentFenceHandle)
                        CloseHandle(device.presentFenceHandle);
                    device.presentFenceHandle = nullptr;
                    display.Stop();
                    flags &= ~(Protocol::ConfigureFlags::HelperPresent | Protocol::ConfigureFlags::AmdPacing);
                }
                shared.Flags = flags;
            }
            else
            {
                display.Stop();
                flags &= ~Protocol::ConfigureFlags::AmdPacing;
                shared.Flags = flags;
            }
            shared.ChildWindow = (flags & Protocol::ConfigureFlags::HelperPresent) ? reinterpret_cast<uint64_t>(display.window) : 0;

            for (size_t i = 0; i < static_cast<size_t>(T::Count); ++i)
            {
                shared.TextureSizes[i] = device.AllocationSize(static_cast<T>(i));
                shared.TextureHandles[i] = 0;
                if (!device.textures[i].handle)
                    continue;
                if (!Duplicate(device.textures[i].handle, shared.TextureHandles[i]))
                    return false;
            }
            shared.InputFenceHandle = shared.OutputFenceHandle = shared.PresentFenceHandle = 0;
            if (!device.wine && (!Duplicate(device.inputFenceHandle, shared.InputFenceHandle) || !Duplicate(device.outputFenceHandle, shared.OutputFenceHandle)))
                return false;
            if ((flags & Protocol::ConfigureFlags::HelperPresent) && !Duplicate(device.presentFenceHandle, shared.PresentFenceHandle))
                return false;

            backend = shared.ConfigureBackend;
            logFirstDxrEvaluate = (flags & Protocol::ConfigureFlags::RayTracingReflections) != 0;
            dxrStartup = logFirstDxrEvaluate ? DxrStartup::Compiling : DxrStartup::Ready;
            nextCameraProgress = 0;
            device.asyncGeneration = fsr.HasFrameGeneration() && (flags & Protocol::ConfigureFlags::AsyncGeneration) != 0;
            connection.Message("%s ready at %ux%u -> %ux%u%s%s", backendName, width, height, outputWidth, outputHeight,
                !fsr.HasFrameGeneration() ? "" : (flags & Protocol::ConfigureFlags::EightBitFrames) ? ", with frame generation (8-bit frames" : ", with frame generation (16-bit frames",
                (flags & Protocol::ConfigureFlags::AsyncGeneration) ? ", on the compute queue)" : fsr.HasFrameGeneration() ? ")" : "");
            return true;
        }

        void ReleaseFailedRayTracing()
        {
            rayTracingFailed = true;
            connection.shared->DXRAvailable = 0;
            if (gDredDevice && gDredDevice->GetDeviceRemovedReason() != S_OK)
                RequireGpu(false, "retire ray tracing");
            RequireGpu(device.Flush(), "retire ray tracing");
            renderer.Release();
            recorder.Stop();
            gameScene.Reset();
        }

        bool Evaluate()
        {
            auto& shared = *connection.shared;
            if (backend == Protocol::Backend::None || (!device.cpuSync && (!device.inputFence || !device.outputFence)))
                return false;

            shared.Progress = Protocol::EvaluateStage::Scene;
            const auto evaluateStart = GetTickCount64();
            const auto received=FrameQpc();
            uint32_t serial=0, cameraSerial=0;
            if (!rayTracingFailed && (flags & Protocol::ConfigureFlags::RayTracingScene))
            {
                if (auto* packet = gameScene.Acquire(shared.GameProcessId))
                {
                    serial=packet->Serial;
                    cameraSerial=packet->FrameSerial;
                    const bool updated = packet->Serial != packet->SeenSerial;
                    const bool newEpoch = capturedEpoch != packet->Frame.SceneEpoch;
                    if (newEpoch) shared.Progress = Protocol::EvaluateStage::SceneReset;
                    // Keep Scene::Build on the direct queue so it never contends with asyncFog/clouds
                    // on device.compute.queue or races with single-buffered scene upload heaps.
                    auto* sceneQueue = device.queue.Get();
                    auto* waitFence = device.cpuSync ? nullptr : device.FrameFence();
                    const uint64_t waitVal = device.cpuSync ? 0ull : device.direct.lastSignal;
                    const bool available = renderer.Update(*packet,device.device.Get(),sceneQueue,Log,
                        dxrStartup == DxrStartup::Compiling,waitFence,waitVal);
                    if (newEpoch) shared.Progress = Protocol::EvaluateStage::Scene;
                    recorder.Observe(*packet,dynamicResolution ? shared.RenderWidth : width,
                        dynamicResolution ? shared.RenderHeight : height,updated,
                        newEpoch,shared.LogPath,Log);
                    capturedEpoch = packet->Frame.SceneEpoch;
                    if (!available) ReleaseFailedRayTracing();
                }
            }

            FrameParams frame;
            frame.width = dynamicResolution ? shared.RenderWidth : width;
            frame.height = dynamicResolution ? shared.RenderHeight : height;
            RequireGpu(frame.width && frame.height && frame.width <= maxWidth && frame.height <= maxHeight, "render dimensions");
            frame.outputWidth = outputWidth;
            frame.outputHeight = outputHeight;
            frame.jitterX = shared.JitterX;
            frame.jitterY = shared.JitterY;
            frame.motionScaleX = shared.MotionScaleX;
            frame.motionScaleY = shared.MotionScaleY;
            frame.cameraNear = shared.CameraNear;
            frame.cameraFar = shared.CameraFar;
            frame.cameraFovY = shared.CameraFovY;
            frame.frameTimeMs = shared.FrameTimeMs;
            frame.sharpness = shared.Sharpness;
            frame.reset = shared.Reset != 0;
            frame.reactive = shared.HasReactive != 0;
            for (int i = 0; i < 3; ++i)
            {
                frame.cameraPosition[i] = shared.CameraPosition[i];
                frame.cameraUp[i] = shared.CameraUp[i];
                frame.cameraRight[i] = shared.CameraRight[i];
                frame.cameraForward[i] = shared.CameraForward[i];
            }
            frame.frameId = shared.FrameId;
            frame.hudLess = shared.HudLess != 0;

            using T = Protocol::Texture;
            const auto* rtFrame = renderer.Frame();
            const bool independent = renderer.IndependentCameraRequested();
            const bool runRtReflections = !rayTracingFailed && (flags & Protocol::ConfigureFlags::RayTracingReflections) != 0 &&
                renderer.Ready() && device.Texture(T::RtReflection) &&
                (independent || (device.Texture(T::RtNormal) && device.Texture(T::RtSpecular)));
            const bool dxrFrame = runRtReflections && rtFrame &&
                (rtFrame->Flags & RayTracingSceneProtocol::ReflectionFlags::Enabled);
            const bool logDxrEvaluate = logFirstDxrEvaluate && dxrFrame;
            if (logDxrEvaluate) Log("DXR first scene ready for frame %llu, recording inputs", frame.frameId);
            shared.Progress = Protocol::EvaluateStage::BeginFrame;
            const auto beginFrameStart = GetTickCount64();
            const bool native = backend == Protocol::Backend::Native;
            const bool sideOutputs = native && shared.NativeSideOutputs;
            RenderScene::DX12::Result rendered;
            ID3D12Resource* reflected = nullptr;
            const bool traceCamera=dxrFrame && independent && (rtFrame->Flags & RayTracingSceneProtocol::ReflectionFlags::Profile);
            const auto beginSlot=traceCamera?FrameQpc():0;
            auto cmd = device.BeginFrame(Device::Work::Evaluate);
            const auto acquired=traceCamera?FrameQpc():0;
            if (traceCamera) device.direct.trace[device.direct.frame].id=frame.frameId;
            device.Stamp(cmd);
            shared.Progress = Protocol::EvaluateStage::Lighting;
            const auto reflectionsStart = GetTickCount64();
            device.Transition(cmd, true, { T::Color, T::Depth, T::Motion, T::Reactive, T::Output });
            if (runRtReflections)
            {
                if (independent) device.Transition(cmd, true, { T::RtReflection });
                else device.Transition(cmd, true, { T::RtNormal, T::RtSpecular, T::RtReflection, T::RtSsr });
                const bool traceStorefronts = rtFrame && (rtFrame->Flags & RayTracingSceneProtocol::ReflectionFlags::Storefronts) &&
                    renderer.HasStorefronts();
                auto glass = traceStorefronts ? device.Texture(T::RtGlassReflection) : nullptr;
                auto glassColor = (independent ? (shared.CameraLayers & Protocol::CameraLayer::Effects) != 0 :
                    rtFrame && (rtFrame->Flags & RayTracingSceneProtocol::ReflectionFlags::HasGlassSceneColor))
                    ? device.Texture(T::RtGlassSceneColor) : nullptr;
                if (glass)
                    device.Transition(cmd, true, { T::RtGlassReflection });
                if (glassColor)
                    device.Transition(cmd, true, { T::RtGlassSceneColor });
                auto diffuse = (independent ? (shared.CameraLayers & Protocol::CameraLayer::Decals) != 0 :
                    rtFrame && (rtFrame->Flags & RayTracingSceneProtocol::ReflectionFlags::HasDiffuse))
                    ? device.Texture(T::RtDiffuse) : nullptr;
                if (diffuse)
                    device.Transition(cmd, true, { T::RtDiffuse });
                auto environment = shared.Environment[3] > 0.f ? device.Texture(T::RtEnvironment) : nullptr;
                if (environment) device.Transition(cmd, true, { T::RtEnvironment });
                auto material = !independent && shared.HasRtMaterial ? device.Texture(T::RtMaterial) : nullptr;
                if (material) device.Transition(cmd, true, { T::RtMaterial });
                auto water = !independent && rtFrame && rtFrame->Water ? device.Texture(T::RtWater) : nullptr;
                if (water) device.Transition(cmd, true, { T::RtWater });
                RenderScene::DX12::ScreenInputs screen{};
                if (!independent)
                {
                    screen.color = device.Texture(T::Color);
                    screen.depth = device.Texture(T::Depth);
                    screen.normal = device.Texture(T::RtNormal);
                    screen.specular = device.Texture(T::RtSpecular);
                    screen.ssr = device.Texture(T::RtSsr);
                    screen.glassColor = glassColor;
                    screen.diffuse = diffuse;
                    screen.material = material;
                    screen.water = water;
                    screen.environment = environment;
                    screen.environmentView = shared.Environment;
                    screen.motion = device.Texture(T::Motion);
                    screen.reactive = frame.reactive ? device.Texture(T::Reactive) : nullptr;
                }
                auto hudOverlay = shared.HasRtHudOverlay ? device.Texture(T::RtHudOverlay) : nullptr;
                if (hudOverlay) device.Transition(cmd, true, { T::RtHudOverlay });
                RenderScene::DX12::Targets targets{frame.width,frame.height,
                    native ? device.Texture(T::Output) : nullptr,device.Texture(T::RtReflection),glass,hudOverlay};
                if (independent && environment)
                {
                    targets.environment = environment;
                    targets.environmentView = shared.Environment;
                }
                if (independent && shared.CameraLayers)
                {
                    targets.layerDepth = device.Texture(T::Depth);
                    if (shared.CameraLayers & Protocol::CameraLayer::Sky) targets.background = device.Texture(T::Color);
                    targets.decalLayer = diffuse;
                    targets.effectLayer = glassColor;
                    if (diffuse && (shared.CameraLayers & Protocol::CameraLayer::Gloss))
                    {
                        targets.decalGloss = device.Texture(T::RtSpecular);
                        device.Transition(cmd,true,{T::RtSpecular});
                    }
                    if (shared.CameraLayers & Protocol::CameraLayer::Cutouts)
                    {
                        targets.coverageLayer = device.Texture(T::RtNormal);
                        targets.layerMotion = device.Texture(T::Motion);
                        device.Transition(cmd,true,{T::RtNormal});
                    }
                }
                device.fog.ticksPerMs = device.compute.ticksPerMs;
                rendered = renderer.Render(cmd,device.direct.frame,targets,Log,
                    independent ? nullptr : &screen,device.compute.queue ? &device.fog : nullptr);
                if (independent && (rendered.failed || (!rendered.pending && frame.frameId % 600 == 0)))
                    device.ReportVideoMemory();
                frame.litColor = rendered.color;
                if (targets.coverageLayer) device.Transition(cmd,false,{T::RtNormal});
                if (targets.decalGloss) device.Transition(cmd,false,{T::RtSpecular});
                if (hudOverlay) device.Transition(cmd, false, { T::RtHudOverlay });
                if (environment) device.Transition(cmd, false, { T::RtEnvironment });
                if (water) device.Transition(cmd, false, { T::RtWater });
                if (material) device.Transition(cmd, false, { T::RtMaterial });
                if (inputs.Available()) reflected = rendered.reflectionMotion;
                if (diffuse)
                    device.Transition(cmd, false, { T::RtDiffuse });
                if (glassColor)
                    device.Transition(cmd, false, { T::RtGlassSceneColor });
                if (glass)
                    device.Transition(cmd, false, { T::RtGlassReflection });
                if (independent) device.Transition(cmd, false, { T::RtReflection });
                else device.Transition(cmd, false, { T::RtNormal, T::RtReflection, T::RtSsr });
            }
            // The optional PSO can become ready several frames after the
            // request. Reset on the actual colour switch in both directions.
            const uint32_t sceneView = rendered.view;
            const bool independentActive = independent && sceneView;
            if (sceneView != previousSceneView || independentActive != previousIndependent)
            {
                frame.reset = true;
                previousSceneView = sceneView;
                previousIndependent = independentActive;
                Log("DXR primary scene view %s (mode %u, independent %u)", sceneView ? "active" : "off",
                    sceneView,unsigned(independentActive));
            }
            if (!native && sceneView >= RayTracingSceneProtocol::RasterView)
            {
                frame.rasterDepth = rendered.depth;
                frame.rasterMotion = rendered.motion;
                frame.motion = frame.rasterMotion;
                frame.reactive = false;
                renderer.TransitionLighting(cmd,frame.rasterDepth,true);
                renderer.TransitionLighting(cmd,frame.rasterMotion,true);
            }
            if (inputs.Available())
            {
                if (reflected) renderer.TransitionLighting(cmd, reflected, true);
                inputs.Dispatch(device, cmd, frame, reflected, false);
                if (reflected) renderer.TransitionLighting(cmd, reflected, false);
            }
            if (runRtReflections && !independent) device.Transition(cmd, false, { T::RtSpecular });
            device.Stamp(cmd);
            if (logDxrEvaluate) Log("DXR first Evaluate: inputs recorded, starting backend dispatch");
            shared.Progress = Protocol::EvaluateStage::Backend;
            const auto upscalerStart = GetTickCount64();
            bool evaluated = true;
            if (native)
            {
                // ResolveLighting writes the shared output directly. With no TLAS or
                // no lighting this frame, preserve the current HDR scene exactly.
                if (!frame.litColor && !sideOutputs)
                    inputs.Dispatch(device, cmd, frame, nullptr, true);
            }
            else
                evaluated = backend == Protocol::Backend::DLSS ? dlss.Evaluate(cmd, device, frame) : fsr.Evaluate(cmd, device, frame);
            device.Stamp(cmd);
            // A failed preparation leaves the upscaled frame: Generate of this frame fails instead
            // Recorded into the same command list, which is not executed when the upscaler failed
            preparedFrame = evaluated && fsr.HasFrameGeneration() && fsr.PrepareFrame(cmd, device, frame);
            shared.Prepared = preparedFrame ? 1u : 0u;
            preparedAt = preparedFrame ? ClockMs() : 0.0;
            if (fsr.HasFrameGeneration())
                device.Stamp(cmd);
            if (fsr.HasFrameGeneration())
            {
                ++generationStats.prepares;
                generationStats.prepareFailed += !preparedFrame;
                generationStats.prepareResets += frame.reset;
                generationStats.prepareGaps += preparedFrameId != 0 && frame.frameId != preparedFrameId + 1;
                generationStats.hudLess += frame.hudLess;
            }
            if (frame.motion && frame.motion != frame.rasterMotion) inputs.Transition(cmd, false);
            if (frame.rasterDepth)
            {
                renderer.TransitionLighting(cmd,frame.rasterDepth,false);
                renderer.TransitionLighting(cmd,frame.rasterMotion,false);
            }
            if (!native && frame.litColor)
                renderer.TransitionLighting(cmd, frame.litColor, false);
            preparedFrameId = frame.frameId;
            preparedHudLess = frame.hudLess;
            device.Transition(cmd, false, { T::Color, T::Depth, T::Motion, T::Reactive, T::Output });

            if (!evaluated)
            {
                renderer.InvalidateHistory();
                // Discard the failed SDK recording. The game's GPU may already be waiting for this output.
                RequireGpu(SUCCEEDED(cmd->Close()), "discard evaluate");
                device.direct.stampCounts[device.direct.frame] = 0;
                cmd = device.BeginFrame(Device::Work::Evaluate);
                frame.litColor = nullptr;
                frame.rasterDepth = frame.rasterMotion = frame.motion = nullptr;
                device.Transition(cmd, true, { T::Color, T::Output });
                inputs.Dispatch(device, cmd, frame, nullptr, true);
                device.Transition(cmd, false, { T::Color, T::Output });
            }
            if (device.wine)
            {
                if (!sideOutputs) device.CopyFromUav(cmd, T::Output);
                if (evaluated && runRtReflections && rendered.reflectionWritten)
                    device.CopyFromUav(cmd, T::RtReflection);
                if (evaluated && rendered.glassWritten)
                    device.CopyFromUav(cmd, T::RtGlassReflection);
            }

            if (logDxrEvaluate) Log("DXR first Evaluate: backend result %d, submitting frame", int(evaluated));
            shared.Progress = Protocol::EvaluateStage::Submit;
            const auto submitStart = GetTickCount64();
            const auto submitting=traceCamera?FrameQpc():0;
            // Answered once the output is in the shared texture
            if (device.cpuSync)
                evaluated = device.SubmitFrameAndWait() && evaluated;
            else
                // The fence always advances, so the game can rely on the values it waits for
                device.SubmitFrame(shared.WaitValue, shared.SignalValue, true);
            if (traceCamera)
                Log("DX12 helper_id=%llu frame=%u epoch=%u serial=%u camera_serial=%u input=%llu output=%llu received=%lld begin_slot=%lld acquired=%lld submitting=%lld submitted=%lld cpu_sync=%u success=%u",
                    frame.frameId,rtFrame->FrameIndex,rtFrame->SceneEpoch,serial,cameraSerial,shared.WaitValue,shared.SignalValue,
                    received,beginSlot,acquired,submitting,FrameQpc(),unsigned(device.cpuSync),unsigned(evaluated));
            // A completed Evaluate acknowledges submission only. While switching
            // cameras, sample the actual shared fences without waiting on either.
            if (dxrFrame && independent && rendered.pending && !device.cpuSync)
            {
                if (submitStart >= nextCameraProgress)
                {
                    Log("DX12 camera pending mode %u frame %llu: input %llu/%llu output %llu/%llu",
                        rtFrame->Fx.Debug,frame.frameId,device.inputFence->GetCompletedValue(),shared.WaitValue,
                        device.outputFence->GetCompletedValue(),shared.SignalValue);
                    nextCameraProgress = submitStart+1000;
                }
            }
            else nextCameraProgress = 0;
            // A cleared reflection while PSOs compile is a successful upscale,
            // but the first actual dispatch still needs the startup watchdog.
            // During this handshake the game has not queued its output wait.
            if (dxrStartup != DxrStartup::Ready && dxrFrame)
            {
                if (!device.cpuSync && !device.WaitFence(device.outputFence.Get(), shared.SignalValue, 5000))
                {
                    const HRESULT removedReason = device.device ? device.device->GetDeviceRemovedReason() : S_OK;
                    Log("DXR startup stall frame %llu: input %llu/%llu, output %llu/%llu, fog %llu/%llu, removed 0x%08X",
                        frame.frameId, device.inputFence->GetCompletedValue(), shared.WaitValue,
                        device.outputFence->GetCompletedValue(), shared.SignalValue,
                        device.fog.done ? device.fog.done->GetCompletedValue() : 0ull, device.fog.serial,
                        unsigned(removedReason));
                    RequireGpu(false, "DXR startup output");
                }
                if (evaluated && !rendered.pending)
                {
                    if (dxrStartup == DxrStartup::Compiling)
                    {
                        // Keep the first packet eligible for GPU gather under
                        // the same timeout as the initial reflection dispatch.
                        dxrStartup = DxrStartup::FirstGather;
                        Log("DXR pipelines ready on frame %llu, enabling scene gather", frame.frameId);
                    }
                    else
                    {
                        dxrStartup = DxrStartup::Ready;
                        Log("DXR startup GPU complete on frame %llu", frame.frameId);
                        device.ReportVideoMemory();
                    }
                }
            }
            if (evaluated) renderer.ConfirmSubmission(rendered);
            shared.Progress = dxrStartup != DxrStartup::Ready && shared.DXRAvailable
                ? Protocol::EvaluateStage::FinishWithoutScene : Protocol::EvaluateStage::Finish;
            const auto end = GetTickCount64();
            static ULONGLONG nextSlowLog = 0;
            if (logDxrEvaluate || (end - evaluateStart >= 50 && end >= nextSlowLog))
            {
                if (logDxrEvaluate) logFirstDxrEvaluate = false;
                else nextSlowLog = end + 1000;
                Log("%s Evaluate frame %llu: %llu ms total (scene %llu, begin frame %llu, reflections %llu, upscaler %llu, submit%s %llu)",
                    logDxrEvaluate ? "DXR first" : "Slow", frame.frameId, end - evaluateStart, beginFrameStart - evaluateStart, reflectionsStart - beginFrameStart,
                    upscalerStart - reflectionsStart, submitStart - upscalerStart, device.cpuSync ? " and wait" : "", end - submitStart);
            }
            // Release() clears Failed(). Retire a failed DXR pass even if the upscaler also failed.
            if (runRtReflections && rendered.failed)
            {
                renderer.MarkFailed();
                ReleaseFailedRayTracing();
            }
            else if (!evaluated && runRtReflections)
            {
                RequireGpu(device.Flush(), "discarded reflection history");
                renderer.ReleasePasses();
            }
            return evaluated;
        }

        CpuInterval untilGenerate, untilPresent;
        double preparedAt = 0.0;
        bool preparedFrame = false;
        uint64_t preparedFrameId = 0;
        bool preparedHudLess = false;

        // What the frame generation was asked, logged every 300 Generate requests
        struct GenerationStats
        {
            uint32_t prepares = 0, prepareFailed = 0, prepareResets = 0, prepareGaps = 0, hudLess = 0;
            uint32_t generates = 0, unprepared = 0, resets = 0, failed = 0, gaps = 0;
            uint64_t lastId = 0;
        } generationStats;

        bool Generate()
        {
            auto& shared = *connection.shared;
            if (!fsr.HasFrameGeneration() || (!device.cpuSync && (!device.inputFence || !device.outputFence)))
                return false;

            // Only after the preparation of the same frame
            bool prepared = preparedFrame && preparedFrameId == shared.FrameId;
            preparedFrame = false;
            if (prepared) untilGenerate.Record("Prepare to Generate request", preparedAt);

            auto& g = generationStats;
            ++g.generates;
            g.unprepared += !prepared;
            g.resets += shared.GenerateReset != 0;
            g.gaps += g.lastId != 0 && shared.FrameId != g.lastId + 1;
            g.lastId = shared.FrameId;

            using T = Protocol::Texture;
            auto cmd = device.BeginFrame(Device::Work::Generate);
            bool generated = false;
            if (prepared)
            {
                device.Transition(cmd, true, { T::Present, T::Generated, T::HudLess });
                device.Stamp(cmd);
                generated = fsr.GenerateFrame(cmd, device, shared.FrameId, shared.GenerateReset != 0,
                    (flags & Protocol::ConfigureFlags::HighDynamicRange) != 0, shared.MaxLuminance);
                device.Stamp(cmd);
                g.failed += !generated;
                device.Transition(cmd, false, { T::Present, T::Generated, T::HudLess });
                if (device.wine)
                    device.CopyFromUav(cmd, T::Generated);
            }

            if (g.generates >= 300)
            {
                // Only when something was off: a reset now and then is a camera cut
                if (g.unprepared || g.failed || g.gaps || g.prepareFailed || g.prepareGaps || g.resets > 2)
                    Log("Frame generation over %u Generate: %u not prepared, %u reset, %u failed, %u with a gap in the frame numbers; "
                    "%u Prepare: %u failed, %u reset, %u with a gap, %u with the frame before the HUD",
                    g.generates, g.unprepared, g.resets, g.failed, g.gaps, g.prepares, g.prepareFailed, g.prepareResets, g.prepareGaps, g.hudLess);
                auto lastId = g.lastId;
                g = {};
                g.lastId = lastId;
            }

            if (device.cpuSync)
            {
                if (generated) return device.SubmitFrameAndWait();
                device.current->stampCounts[device.current->frame] = 0;
                RequireGpu(SUCCEEDED(cmd->Close()), "discard generation");
                return false;
            }

            device.SubmitFrame(shared.WaitValue, shared.SignalValue, generated);
            return generated;
        }

        // Presentation: with PresentGenerate the frame between the one before and this one is generated first, on the
        // compute queue with FrameGenerationAsyncCompute; the present thread shows both
        bool Present()
        {
            auto& shared = *connection.shared;
            if (!display.Ready())
                return false;

            Display::Job job;
            if (shared.PresentGenerate && preparedFrame && preparedFrameId == shared.FrameId)
            {
                job.preparedAt = preparedAt;
                untilPresent.Record("Prepare to Present request", preparedAt);
            }
            job.reset = shared.GenerateReset != 0;
            job.inputValue = shared.WaitValue;
            job.presentValue = shared.SignalValue;
            job.syncInterval = std::min(shared.SyncInterval, 4u);
            job.delay = std::clamp(shared.PresentDelay, 0.0f, 1.0f);
            if (display.AmdPacing())
                return PresentAmd(job);
            bool ok = true;
            if (shared.PresentGenerate && fsr.HasFrameGeneration())
            {
                // Only after the preparation of the same frame
                bool prepared = preparedFrame && preparedFrameId == shared.FrameId;
                preparedFrame = false;
                auto& g = generationStats;
                ++g.generates;
                g.unprepared += !prepared;
                g.resets += shared.GenerateReset != 0;
                g.gaps += g.lastId != 0 && shared.FrameId != g.lastId + 1;
                g.lastId = shared.FrameId;

                if (prepared)
                {
                    using T = Protocol::Texture;
                    auto cmd = device.BeginFrame(Device::Work::Generate);
                    device.Transition(cmd, true, { T::Present, T::Generated, T::HudLess });
                    device.Stamp(cmd);
                    bool generated = fsr.GenerateFrame(cmd, device, shared.FrameId, shared.GenerateReset != 0,
                        (flags & Protocol::ConfigureFlags::HighDynamicRange) != 0, shared.MaxLuminance);
                    device.Stamp(cmd);
                    device.Transition(cmd, false, { T::Present, T::Generated, T::HudLess });
                    g.failed += !generated;
                    shared.GenerationAccepted = generated;
                    ok = generated;
                    job.generatedValue = device.SubmitGenerated(shared.WaitValue, generated);
                    // Nothing to interpolate from after a reset: the rendered frame alone
                    job.showGenerated = generated && shared.GenerateReset == 0;
                }

                if (g.generates >= 300)
                {
                    if (g.unprepared || g.failed || g.gaps || g.prepareFailed || g.prepareGaps || g.resets > 2)
                        Log("Frame generation over %u Present: %u not prepared, %u reset, %u failed, %u with a gap in the frame numbers; "
                        "%u Prepare: %u failed, %u reset, %u with a gap, %u with the frame before the HUD",
                        g.generates, g.unprepared, g.resets, g.failed, g.gaps, g.prepares, g.prepareFailed, g.prepareResets, g.prepareGaps, g.hudLess);
                    auto lastId = g.lastId;
                    g = {};
                    g.lastId = lastId;
                }
            }
            display.Post(job);
            // A failed generation still presents the rendered frame (counted above)
            static uint32_t reported = 0;
            if (!ok && reported++ < 5)
                Log("Frame generation failed: the rendered frame alone");
            return true;
        }

        // AmdPacing: configured for this frame again, the last configuration before its Present, which generates the frame
        // before it when asked and prepared; shown here, so the next request waits for AMD's Present
        bool PresentAmd(const Display::Job& job)
        {
            auto& shared = *connection.shared;
            bool prepared = preparedFrame && preparedFrameId == shared.FrameId;
            preparedFrame = false;
            bool generate = shared.PresentGenerate && prepared;
            if (shared.PresentGenerate)
            {
                auto& g = generationStats;
                ++g.generates;
                g.unprepared += !prepared;
                g.resets += shared.GenerateReset != 0;
                g.gaps += g.lastId != 0 && shared.FrameId != g.lastId + 1;
                g.lastId = shared.FrameId;
                if (g.generates >= 300)
                {
                    if (g.unprepared || g.gaps || g.prepareFailed || g.prepareGaps || g.resets > 2)
                        Log("Frame generation over %u Present: %u not prepared, %u reset, %u with a gap in the frame numbers; "
                        "%u Prepare: %u failed, %u reset, %u with a gap, %u with the frame before the HUD",
                        g.generates, g.unprepared, g.resets, g.gaps, g.prepares, g.prepareFailed, g.prepareResets, g.prepareGaps, g.hudLess);
                    auto lastId = g.lastId;
                    g = {};
                    g.lastId = lastId;
                }
            }
            fsr.SetSwapChainReset(shared.GenerateReset != 0);
            using T = Protocol::Texture;
            if (!fsr.ConfigureGeneration(generate, shared.FrameId, generate && preparedHudLess ? device.Texture(T::HudLess) : nullptr) && generate)
            {
                generate = false;
                fsr.ConfigureGeneration(false, shared.FrameId, nullptr);
            }
            shared.GenerationAccepted = generate;
            display.ShowAmd(job, generate);
            return true;
        }

    public:
        int Run(const std::wstring& name)
        {
            if (!connection.Open(name))
                return 1;

            auto& shared = *connection.shared;
            gLog = _wfopen(shared.LogPath, L"w");
            Log("GTAIV.EFLC.FusionFix upscaler helper started for process %u", shared.GameProcessId);

            // The game's GPU work waits for what this submits: a helper that gets the CPU late, behind the game's own
            // busy threads, holds up the frame and the game's next request alike. Its work is short and it sleeps between.
            bool raised = SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS) && SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
            Log("Priority %s", raised ? "raised: above normal, highest thread" : "could not be raised");

            LUID luid{ shared.AdapterLuidLow, shared.AdapterLuidHigh };
            if (!device.Create(luid))
            {
                connection.Message("D3D12 device could not be created on the game's adapter");
                connection.Respond(Protocol::Status::Failed, shared.RequestSerial);
                return 2;
            }

            DXGI_ADAPTER_DESC1 adapterDesc{};
            device.adapter->GetDesc1(&adapterDesc);
            Log("Adapter: %ls", adapterDesc.Description);
            const bool radv = RenderScene::DX12::IsRadv(adapterDesc);
            renderer.SetAdapter(adapterDesc.VendorId, adapterDesc.DeviceId, radv, L"FusionFix");
            if (radv) Log("RADV: using direct DXR reflection shading without material queues");

            // The runtimes are shipped in the game folder, next to vulkan.dll
            std::vector<std::wstring> searchPaths = { shared.GameDirectory, shared.PluginsDirectory };
            std::string dlssMessage;
            std::string fsrMessage;
            if (adapterDesc.VendorId == 0x10DE)
                dlss.Init(device.device.Get(), searchPaths, shared.PluginsDirectory, dlssMessage);
            else
                dlssMessage = "DLSS is not available: not an NVIDIA GPU";
            fsr.Init(device.device.Get(), searchPaths, fsrMessage);

            Log("%s", dlssMessage.c_str());
            Log("%s", fsrMessage.c_str());
            D3D12_FEATURE_DATA_D3D12_OPTIONS5 options{};
            shared.DXRAvailable = SUCCEEDED(device.device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options, sizeof(options))) &&
                options.RaytracingTier >= D3D12_RAYTRACING_TIER_1_1;
            Log("Native DXR 1.1 available: %u", shared.DXRAvailable);
            shared.DLSSAvailable = dlss.available;
            shared.FSRAvailable = fsr.available;
            shared.FrameGenerationAvailable = fsr.available && fsr.frameGenerationAvailable;
            connection.Message("%s; %s", dlssMessage.c_str(), fsrMessage.c_str());
            connection.Respond(Protocol::Status::Ok, shared.RequestSerial);

            HANDLE handles[] = { connection.request, connection.game };
            uint32_t handled = 0;
            while (true)
            {
                // A delayed event can arrive after the serial was picked up
                // on timeout. Never submit the same command or signal twice.
                const auto wait = WaitForMultipleObjects(2, handles, FALSE, 50);
                if (wait != WAIT_OBJECT_0 && wait != WAIT_TIMEOUT)
                    break;

                MemoryBarrier();
                const auto serial = shared.RequestSerial;
                if (serial == handled) continue;
                handled = serial;
                MemoryBarrier();
                if (wait == WAIT_TIMEOUT)
                    Log("Request %u observed without notification", serial);
                auto command = shared.RequestCommand;
                if (command == Protocol::Command::Shutdown)
                {
                    connection.Respond(Protocol::Status::Ok, serial);
                    break;
                }

                bool ok = false;
                switch (command)
                {
                case Protocol::Command::Configure:
                    ok = Configure();
                    if (!ok)
                        Log("Configure failed");
                    break;
                case Protocol::Command::Evaluate:
                {
                    ok = Evaluate();
                    // The first frame, and the first failures
                    static uint32_t evaluated = 0, failed = 0;
                    if (ok && evaluated++ == 0)
                        Log("First frame upscaled");
                    if (!ok && failed++ < 5)
                        Log("Evaluate failed");
                    break;
                }
                case Protocol::Command::Generate:
                {
                    ok = Generate();
                    static uint32_t generated = 0, failed = 0;
                    if (ok && generated++ == 0)
                        Log("First frame generated");
                    if (!ok && failed++ < 5)
                        Log("Generate failed");
                    break;
                }
                case Protocol::Command::Present:
                {
                    ok = Present();
                    static uint32_t failed = 0;
                    if (!ok && failed++ < 5)
                        Log("Present failed");
                    break;
                }
                case Protocol::Command::Hide:
                    display.Hide();
                    ok = true;
                    break;
                default: break;
                }
                connection.Respond(ok ? Protocol::Status::Ok : Protocol::Status::Failed, serial);
            }

            // Both queues done before their work's resources go
            display.Release();
            RequireGpu(device.Flush(), "queue drain");
            dlss.Shutdown();
            fsr.Shutdown();
            inputs = {};
            device.ReleaseTextures();
            recorder.Close();
            Log("Helper stopped");
            std::lock_guard lock(logMutex);
            if (gLog) fclose(gLog);
            gLog = nullptr;
            return 0;
        }
    };
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int)
{
    int argc = 0;
    auto argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return 1;
    if (argc >= 2 && (std::wstring_view(argv[1]) == L"--scene-replay" ||
                      std::wstring_view(argv[1]) == L"--scene-benchmark" ||
                      std::wstring_view(argv[1]) == L"--scene-stability" ||
                      std::wstring_view(argv[1]) == L"--scene-trajectory" ||
                      std::wstring_view(argv[1]) == L"--scene-startup" ||
                      std::wstring_view(argv[1]) == L"--scene-converged" ||
                      std::wstring_view(argv[1]) == L"--scene-reference" ||
                      std::wstring_view(argv[1]) == L"--scene-blas-study" ||
                      std::wstring_view(argv[1]) == L"--scene-lod-sweep" ||
                      std::wstring_view(argv[1]) == L"--scene-geometry" ||
                      std::wstring_view(argv[1]) == L"--scene-preview" ||
                      std::wstring_view(argv[1]) == L"--scene-demo" ||
                      std::wstring_view(argv[1]) == L"--scene-import" ||
                      std::wstring_view(argv[1]) == L"--scene-info"))
    {
        const int result = SceneReplay::Command(argc,argv,&GtaIV::UpgradeArchive,RayTracingSceneProtocol::TickerStyle);
        LocalFree(argv);
        return result;
    }
    if (argc < 3 || std::wstring_view(argv[1]) != Protocol::ArgumentName)
    {
        LocalFree(argv);
        return 0;
    }

    std::wstring name = argv[2];
    LocalFree(argv);

    Helper helper;
    return helper.Run(name);
}
