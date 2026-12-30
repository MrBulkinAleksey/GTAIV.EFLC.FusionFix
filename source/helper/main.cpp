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
#include <bit>
#include <cmath>
#include <cstdarg>
#include <cstring>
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
#include <system_error>
#include <thread>
#include <utility>

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_helpers.h>

#include <ffx_api.h>
#include <ffx_api_loader.h>
#include <ffx_upscale.h>
#include <ffx_framegeneration.h>
#include <dx12/ffx_api_dx12.h>
#include <dx12/ffx_api_framegeneration_dx12.h>

#include "upscaler_protocol.hpp"
#include "own_frameinterpolation.hpp"
#include "frame_clock.hpp"
#include "upscaler_copy.hpp"
#include "d3d12_fence.hpp"
#include "PrepareInputs.h"
#include "ShadowMotion.h"
#include "StoreShadowMotion.h"
#include "SpatialFallback.h"
#include "gtaivscene.hpp"
#include "renderer/materials.hpp"
#include "renderer/frame_pacing.hpp"
#include "renderer/residency.hpp"
#include "renderer/retry.hpp"
#include "renderer/view.hpp"
#include "renderer_dx12.hpp"
#include "renderer_dlssnr.hpp"

using Microsoft::WRL::ComPtr;
using RenderScene::GenerationDispatch;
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

    LONG WINAPI UnhandledCrashFilter(EXCEPTION_POINTERS* info)
    {
        static std::atomic<bool> crashing{ false };
        if (crashing.exchange(true))
            return EXCEPTION_CONTINUE_SEARCH;

        std::unique_lock lock(logMutex, std::try_to_lock);
        if (!gLog)
            return EXCEPTION_CONTINUE_SEARCH;

        auto describeAddress = [](const void* addr, char* buf, size_t size)
        {
            HMODULE mod = nullptr;
            if (addr && GetModuleHandleExA(
                    GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                    reinterpret_cast<LPCSTR>(addr), &mod) && mod)
            {
                char path[MAX_PATH]{};
                const DWORD n = GetModuleFileNameA(mod, path, MAX_PATH);
                const char* name = path;
                if (n)
                {
                    if (const char* slash = strrchr(path, '\\')) name = slash + 1;
                    else if (const char* fslash = strrchr(path, '/')) name = fslash + 1;
                }
                else
                {
                    name = "<unknown>";
                }
                const auto offset = reinterpret_cast<uintptr_t>(addr) - reinterpret_cast<uintptr_t>(mod);
                snprintf(buf, size, "%s+0x%llX (0x%016llX)", name,
                    static_cast<unsigned long long>(offset),
                    static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(addr)));
            }
            else
            {
                snprintf(buf, size, "0x%016llX",
                    static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(addr)));
            }
        };

        SYSTEMTIME time{};
        GetLocalTime(&time);
        const auto* rec = info ? info->ExceptionRecord : nullptr;
        const auto* ctx = info ? info->ContextRecord : nullptr;
        char where[320]{};
        describeAddress(rec ? rec->ExceptionAddress : nullptr, where, sizeof(where));

        fprintf(gLog, "[%02d:%02d:%02d.%03d] [UpscalerHelper] CRASH: exception 0x%08X at %s (tid %lu)\n",
            time.wHour, time.wMinute, time.wSecond, time.wMilliseconds,
            rec ? static_cast<unsigned>(rec->ExceptionCode) : 0u,
            where, static_cast<unsigned long>(GetCurrentThreadId()));

        if (rec && rec->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && rec->NumberParameters >= 2)
        {
            const char* op = rec->ExceptionInformation[0] == 0 ? "read" :
                (rec->ExceptionInformation[0] == 1 ? "write" :
                (rec->ExceptionInformation[0] == 8 ? "execute" : "access"));
            fprintf(gLog, "[%02d:%02d:%02d.%03d] [UpscalerHelper] CRASH: AV %s 0x%016llX\n",
                time.wHour, time.wMinute, time.wSecond, time.wMilliseconds,
                op, static_cast<unsigned long long>(rec->ExceptionInformation[1]));
        }

#if defined(_M_X64) || defined(__x86_64__)
        if (ctx)
        {
            fprintf(gLog,
                "[%02d:%02d:%02d.%03d] [UpscalerHelper] CRASH: RIP=0x%016llX RSP=0x%016llX RBP=0x%016llX "
                "RAX=0x%016llX RBX=0x%016llX RCX=0x%016llX RDX=0x%016llX\n",
                time.wHour, time.wMinute, time.wSecond, time.wMilliseconds,
                static_cast<unsigned long long>(ctx->Rip), static_cast<unsigned long long>(ctx->Rsp),
                static_cast<unsigned long long>(ctx->Rbp), static_cast<unsigned long long>(ctx->Rax),
                static_cast<unsigned long long>(ctx->Rbx), static_cast<unsigned long long>(ctx->Rcx),
                static_cast<unsigned long long>(ctx->Rdx));
        }
#endif

        void* frames[16]{};
        const USHORT captured = RtlCaptureStackBackTrace(0, 16, frames, nullptr);
        for (USHORT i = 0; i < captured; ++i)
        {
            char frameBuf[320]{};
            describeAddress(frames[i], frameBuf, sizeof(frameBuf));
            fprintf(gLog, "[%02d:%02d:%02d.%03d] [UpscalerHelper] CRASH:   #%02u %s\n",
                time.wHour, time.wMinute, time.wSecond, time.wMilliseconds,
                static_cast<unsigned>(i), frameBuf);
        }

        fflush(gLog);
        return EXCEPTION_CONTINUE_SEARCH;
    }

    ID3D12Device* gDredDevice = nullptr;

    enum class GpuStage : uint32_t
    {
        Idle = 0,
        DxrRender,
        UpscaleInputs,
        Upscaler,
        NeuralRendering,
        ShadowMotion,
        FrameGenPrepare,
        CopyOutput,
        FrameDone,
        Count
    };

    const char* GpuStageName(uint32_t stage)
    {
        switch (static_cast<GpuStage>(stage))
        {
        case GpuStage::Idle: return "idle";
        case GpuStage::DxrRender: return "DXR";
        case GpuStage::UpscaleInputs: return "upscale inputs";
        case GpuStage::Upscaler: return "upscaler";
        case GpuStage::NeuralRendering: return "neural rendering";
        case GpuStage::ShadowMotion: return "shadow motion";
        case GpuStage::FrameGenPrepare: return "FG prepare";
        case GpuStage::CopyOutput: return "copy output";
        case GpuStage::FrameDone: return "frame done";
        default: return "unknown";
        }
    }

    std::atomic<const volatile uint32_t*> gGpuTrailData{nullptr};
    std::atomic<uint32_t> gGpuTrailSubmitted{0};
    std::atomic<uint64_t> gGpuTrailFrame{0};

    void LogDredDiagnostics()
    {
        if (const auto* trail = gGpuTrailData.load(std::memory_order_acquire))
        {
            const uint32_t completed = *trail;
            const uint32_t submitted = gGpuTrailSubmitted.load(std::memory_order_relaxed);
            const uint64_t frame = gGpuTrailFrame.load(std::memory_order_relaxed);
            Log("GPU stage breadcrumb: last completed '%s' (%u), last recorded '%s' (%u), frame %llu",
                GpuStageName(completed), completed, GpuStageName(submitted), submitted,
                static_cast<unsigned long long>(frame));
        }
        if (!gDredDevice) return;
        const HRESULT reason = gDredDevice->GetDeviceRemovedReason();
        Log("D3D12 DeviceRemovedReason: 0x%08X", unsigned(reason));
        ComPtr<ID3D12DeviceRemovedExtendedData> dred;
        const auto query = gDredDevice->QueryInterface(IID_PPV_ARGS(&dred));
        if (FAILED(query) || !dred)
        {
            Log("DRED interface unavailable (0x%08X)", unsigned(query));
            return;
        }
        D3D12_DRED_PAGE_FAULT_OUTPUT pf{};
        const auto pageStatus = dred->GetPageFaultAllocationOutput(&pf);
        if (SUCCEEDED(pageStatus) && pf.PageFaultVA)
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
        const auto breadcrumbStatus = dred->GetAutoBreadcrumbsOutput(&bc);
        unsigned lists = 0, nodes = 0, started = 0, queued = 0;
        if (SUCCEEDED(breadcrumbStatus))
        {
            // Many presentation lists may still be queued ahead of the
            // first partially executed list in DRED enumeration order.
            for (auto* node = bc.pHeadAutoBreadcrumbNode; node; node = node->pNext)
            {
                ++lists;
                if (!node->pLastBreadcrumbValue || !node->pCommandHistory || !node->BreadcrumbCount)
                    continue;
                const UINT32 done = *node->pLastBreadcrumbValue;
                if (done >= node->BreadcrumbCount) continue;
                ++nodes;
                if (done)
                {
                    if (started >= 12) continue;
                    ++started;
                }
                else
                {
                    if (queued >= 12) continue;
                    ++queued;
                }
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
        Log("DRED page fault query 0x%08X (VA reported %u), breadcrumbs 0x%08X (%u lists inspected, %u incomplete, "
            "%u started and %u queued shown)", unsigned(pageStatus), unsigned(pf.PageFaultVA != 0),
            unsigned(breadcrumbStatus), lists, nodes, started, queued);
    }

    // -----------------------------------------------------------------------------------------------
    // A broken queue cannot safely recycle command allocators or acknowledge more shared work.
    // The game observes process exit, retires the imports and starts a fresh helper.
    void RequireGpu(bool ok, const char* operation)
    {
        if (ok) return;
        // The display and render threads may observe the same removal.
        // Let the first observer finish its report before terminating.
        static std::mutex failureMutex;
        std::lock_guard lock(failureMutex);
        LogDredDiagnostics();
        Log("Retiring helper after GPU failure in %s", operation);
        TerminateProcess(GetCurrentProcess(), ERROR_DEVICE_NOT_AVAILABLE);
        std::abort();
    }

    int64_t FrameQpc()
    {
        return Win32FrameClock::Now().QuadPart;
    }

    bool PairExpired(int64_t start)
    {
        return RenderScene::FrameExpired(start,FrameQpc(),Win32FrameClock::Frequency());
    }

    struct CpuInterval
    {
        double total{}, peak{};
        unsigned samples{};

        void Record(const char* label, int64_t start)
        {
            if (!start) return;
            const double ms = Win32FrameClock::Milliseconds(FrameQpc() - start);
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

        // The game can reuse this packet as soon as the serial is visible.
        void Respond(Protocol::Status status, uint32_t serial)
        {
            shared->PublishResponse(status, serial);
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
        ComPtr<ID3D12Fence> ownFence;       // own interpolation: serializes history reuse across queues
        uint64_t ownValue = 0;
        bool ownRecording = false;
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
                bool beforeWait = false, reset = false, splitInputs = false;
                const char* shadowPass = nullptr;
                bool sunPresent = false, shadowEligible = false, partialMotion = false;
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
                list->SetName(type == D3D12_COMMAND_LIST_TYPE_DIRECT ? L"HelperDirect" : L"HelperCompute");
                if (FAILED(list->Close())) return false;
                uint64_t frequency = 0;
                if (SUCCEEDED(queue->GetTimestampFrequency(&frequency)) && frequency)
                    ticksPerMs = static_cast<double>(frequency) / 1000.0;
                return true;
            }
        };
        RenderScene::DX12::AsyncFog<Frames> fog;
        ComPtr<ID3D12GraphicsCommandList> inputBarriers;
        ComPtr<ID3D12GraphicsCommandList> splitList;
        bool stagedInputs = false;
        bool splitFrame = false;
        ComPtr<ID3D12Resource> trailUpload;
        ComPtr<ID3D12Resource> trailReadback;
        const volatile uint32_t* trailData = nullptr;

        ~Device()
        {
            gGpuTrailData.store(nullptr, std::memory_order_release);
        }

        void CreateStageTrail()
        {
            constexpr uint32_t count = static_cast<uint32_t>(GpuStage::Count);
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            desc.Width = 256;
            desc.Height = 1;
            desc.DepthOrArraySize = 1;
            desc.MipLevels = 1;
            desc.SampleDesc.Count = 1;
            desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

            D3D12_HEAP_PROPERTIES uploadHeap{};
            uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
            D3D12_HEAP_PROPERTIES readbackHeap{};
            readbackHeap.Type = D3D12_HEAP_TYPE_READBACK;

            void* upMapped = nullptr;
            void* rbMapped = nullptr;
            if (FAILED(device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &desc,
                    D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&trailUpload))) ||
                FAILED(trailUpload->Map(0, nullptr, &upMapped)) || !upMapped)
            {
                trailUpload.Reset();
                return;
            }
            auto* ids = static_cast<uint32_t*>(upMapped);
            for (uint32_t i = 0; i < count; ++i) ids[i] = i;
            trailUpload->Unmap(0, nullptr);

            if (FAILED(device->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &desc,
                    D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&trailReadback))) ||
                FAILED(trailReadback->Map(0, nullptr, &rbMapped)) || !rbMapped)
            {
                trailUpload.Reset();
                trailReadback.Reset();
                return;
            }
            std::memset(rbMapped, 0, sizeof(uint32_t));
            trailData = static_cast<const volatile uint32_t*>(rbMapped);
            gGpuTrailData.store(trailData, std::memory_order_release);
        }

        void MarkStage(ID3D12GraphicsCommandList* cmd, GpuStage stage, uint64_t frameId = 0)
        {
            if (!cmd || !trailUpload || !trailReadback) return;
            const uint32_t id = static_cast<uint32_t>(stage);
            cmd->CopyBufferRegion(trailReadback.Get(), 0, trailUpload.Get(),
                static_cast<UINT64>(id) * sizeof(uint32_t), sizeof(uint32_t));
            gGpuTrailSubmitted.store(id, std::memory_order_relaxed);
            if (frameId) gGpuTrailFrame.store(frameId, std::memory_order_relaxed);
        }

        ID3D12GraphicsCommandList* ActiveList(Ring& r) const
        {
            return fog.pending ? fog.tail.Get() : splitFrame ? splitList.Get() : r.list.Get();
        }

        // Split a long direct-queue Evaluate submission between DXR and
        // Upscaler/FrameGen so AMD's single graphics ring can preempt for
        // the compositor/Present between the two halves without extra fences.
        ID3D12GraphicsCommandList* SplitFrameList(ID3D12GraphicsCommandList* cmd)
        {
            if (!cmd || fog.pending || splitFrame || current != &direct) return cmd;
            auto& r = *current;
            auto* allocator = r.allocators[r.frame].Get();
            const HRESULT hr = splitList ? splitList->Reset(allocator, nullptr) :
                device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr, IID_PPV_ARGS(&splitList));
            if (FAILED(hr)) return cmd;
            if (FAILED(cmd->Close()))
            {
                splitList->Close();
                return cmd;
            }
            splitFrame = true;
            return splitList.Get();
        }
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
        // Tracing can split input refinement and shadow motion. Reserve two more
        // slots for the command list end and the pre-fence timestamp.
        static constexpr uint32_t MaxStages = RenderScene::EvaluateStages::MaxStamps;
        static constexpr uint32_t WaitMarker = MaxStages + 1;
        static constexpr uint32_t StampsPerFrame = WaitMarker + 1;
        ComPtr<ID3D12QueryHeap> queryHeap;
        ComPtr<ID3D12Resource> queryReadback;
        const uint64_t* queryData = nullptr;
        struct GpuStats
        {
            uint32_t evaluates = 0, generates = 0, prepares = 0, asyncGenerates = 0;
            double inputsMs = 0.0, upscale = 0.0, prepare = 0.0, generate = 0.0, evaluateStages = 0.0;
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
            if (!queryHeap || !r.ticksPerMs || r.stampCounts[r.frame] >= MaxStages)
                return;
            cmd->EndQuery(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, r.stampBase + r.frame * StampsPerFrame + r.stampCounts[r.frame]++);
        }

        void MarkInputRefinement(ID3D12GraphicsCommandList* cmd)
        {
            auto& trace = current->trace[current->frame];
            if (!trace.id) return;
            trace.splitInputs = true;
            Stamp(cmd);
        }

        // The extra marker includes the queue submission gap around Wait.
        void MarkBeforeInput(Ring& r)
        {
            const auto slot=r.frame;
            if (!r.trace[slot].id || !r.stampCounts[slot]) return;
            auto& marker=r.markers[slot];
            // The main list is closed and the allocator is fenced by this
            // same slot. Failure to allocate instrumentation is nonfatal.
            if (!marker)
            {
                if (FAILED(device->CreateCommandList(0,r.list->GetType(),r.allocators[slot].Get(),
                    nullptr,IID_PPV_ARGS(&marker)))) return;
            }
            else if (FAILED(marker->Reset(r.allocators[slot].Get(),nullptr))) return;
            const auto index=r.stampBase+slot*StampsPerFrame+WaitMarker;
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
            auto count = r.stampCounts[r.frame];
            if (!count) return;
            const auto first = r.stampBase + r.frame * StampsPerFrame;
            auto* last = ActiveList(r);
            // Append the diagnostic end directly after the valid stages. Resolve
            // once without crossing an unwritten Prepare or Generate slot.
            if (r.trace[r.frame].id)
                last->EndQuery(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, first + count++);
            last->ResolveQueryData(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, first, count,
                queryReadback.Get(), sizeof(uint64_t) * first);
        }

        // The allocator fence has retired every timestamp in this slot.
        void ReadStamps(Ring& r, uint32_t slot)
        {
            auto count = r.stampCounts[slot];
            auto work = r.stampWork[slot];
            r.stampCounts[slot] = 0;
            r.stampWork[slot] = Work::None;
            if (!queryData || count < 2)
                return;
            const auto* t = queryData + r.stampBase + slot * StampsPerFrame;
            const auto& trace = r.trace[slot];
            const auto stages = RenderScene::EvaluateStages::Decode(count,trace.splitInputs,trace.shadowPass != nullptr);
            if (work == Work::Evaluate && !stages.inputsReady) return;
            if (!RenderScene::OrderedGpuTimestamps(t, count + (trace.id ? 1u : 0u))) return;
            auto ms = [&](uint32_t from, uint32_t to) { return static_cast<double>(t[to] - t[from]) / r.ticksPerMs; };
            auto& g = gpuStats;
            if (trace.id)
            {
                uint64_t gpu = 0, qpc = 0;
                const auto a = FrameQpc();
                if (FAILED(r.queue->GetClockCalibration(&gpu, &qpc))) qpc = 0;
                const auto b = FrameQpc();
                const bool validWait = trace.beforeWait && t[WaitMarker] <= t[0];
                const auto waitTick = validWait ? t[WaitMarker] : 0ull;
                const auto waitSpan = validWait ? ms(WaitMarker, 0) : -1.;
                if (work == Work::Generate)
                    Log("DX12 generate_id=%llu slot=%u compute=%u reset=%u start_tick=%llu end_tick=%llu wait_tick=%llu wait_span_ms=%.6f generate_ms=%.6f tail_ms=%.6f gpu_ref=%llu qpc_ref=%llu calibration_ticks=%lld ticks_ms=%.6f",
                        trace.id, slot, unsigned(&r == &compute), unsigned(trace.reset), t[0], t[count], waitTick, waitSpan,
                        ms(0,1), ms(1,count), gpu, qpc, b-a, r.ticksPerMs);
                else if (work == Work::Evaluate)
                    Log("DX12 gpu_id=%llu slot=%u start_tick=%llu end_tick=%llu wait_tick=%llu wait_span_ms=%.6f inputs_ms=%.6f upscale_ms=%.6f prepare_ms=%.6f evaluate_ms=%.6f gpu_ref=%llu qpc_ref=%llu calibration_ticks=%lld ticks_ms=%.6f scene_ms=%.6f refine_ms=%.6f tail_ms=%.6f"
                        " shadow_pass=%s shadow_ms=%.6f sdk_prepare_ms=%.6f sun_present=%u shadow_eligible=%u partial_motion=%u",
                        trace.id, slot, t[0], t[count], waitTick, waitSpan,
                        ms(0,stages.inputsReady), ms(stages.inputsReady,stages.upscaled),
                        stages.prepared ? ms(stages.upscaled,count-1) : -1., ms(0,count), gpu, qpc, b-a, r.ticksPerMs,
                        ms(0,1), trace.splitInputs ? ms(1,stages.inputsReady) : -1., ms(count-1,count),
                        trace.shadowPass ? trace.shadowPass : "none",
                        trace.shadowPass ? ms(stages.upscaled,stages.prepareStart) : -1.,
                        stages.prepared ? ms(stages.prepareStart,count-1) : -1.,
                        unsigned(trace.sunPresent), unsigned(trace.shadowEligible), unsigned(trace.partialMotion));
            }
            if (work == Work::Evaluate)
            {
                ++g.evaluates;
                g.inputsMs += ms(0,stages.inputsReady);
                auto upscale = ms(stages.inputsReady,stages.upscaled);
                g.upscale += upscale;
                g.upscaleMax = std::max(g.upscaleMax, upscale);
                if (stages.prepared)
                {
                    ++g.prepares;
                    g.prepare += ms(stages.upscaled,count-1);
                }
                g.evaluateStages += ms(0, count - 1);
            }
            else if (work == Work::Generate)
            {
                ++g.generates;
                g.asyncGenerates += &r == &compute;
                auto generate = ms(0, 1);
                g.generate += generate;
                g.generateMax = std::max(g.generateMax, generate);
            }

            if (g.evaluates >= 300)
            {
                Log("GPU milliseconds of the helper's work over %u frames: DXR and inputs %.3f, upscaler %.3f (%.3f at most), Evaluate stages %.3f",
                    g.evaluates, g.inputsMs / g.evaluates, g.upscale / g.evaluates, g.upscaleMax, g.evaluateStages / g.evaluates);
                // AMD records generation inside Present, outside our timestamp rings.
                // Prepare and manual Generate also retire in independent windows.
                if (g.prepares)
                    Log("  frame generation: prepare %.3f ms over %u frames", g.prepare / g.prepares, g.prepares);
                if (g.generates)
                    Log("  manual generation: %.3f ms (%.3f at most) over %u frames (%u on the compute queue)",
                        g.generate / g.generates, g.generateMax, g.generates, g.asyncGenerates);
                ReportVideoMemory();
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
                const auto status = D3D12GetDebugInterface(IID_PPV_ARGS(&dredSettings));
                if (SUCCEEDED(status) && dredSettings)
                {
                    dredSettings->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
                    dredSettings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
                }
                else Log("DRED settings unavailable (0x%08X)", unsigned(status));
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
            fog.ticksPerMs = compute.ticksPerMs;

            if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&localFence))) ||
                FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&generatedFence))) ||
                FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&ownFence))))
                return false;

            CreateTimestamps();
            CreateStageTrail();
            fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            return fenceEvent != nullptr;
        }

        bool WaitFence(ID3D12Fence* fence, uint64_t value, DWORD timeout)
        {
            return D3D12Sync::WaitForFence(fence, value, fenceEvent, timeout);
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

        void MarkOwnRecording() { ownRecording = true; }

        bool RetireOwnWork()
        {
            if (!ownValue) return true;
            return ownFence && WaitFence(ownFence.Get(), ownValue, 2000);
        }

        // Command list of one frame
        ID3D12GraphicsCommandList* BeginFrame(Work work, uint64_t timingFrameId = 0, bool reset = false,
            bool stageInputs = false)
        {
            fog.pending = false;
            splitFrame = false;
            ownRecording = false;
            current = work == Work::Generate && asyncGeneration && compute.queue ? &compute : &direct;
            auto& r = *current;
            r.frame = (r.frame + 1) % Frames;
            auto fence = r.allocatorFences[r.frame] ? r.allocatorFences[r.frame] : FrameFence();
            if (fence)
                RequireGpu(WaitFence(fence, r.allocatorValues[r.frame], 2000), "frame fence");
            // Timestamps the GPU wrote: only once it is past the frame
            if (r.stampCounts[r.frame] && fence)
                ReadStamps(r, r.frame);
            r.stampCounts[r.frame] = 0;
            r.stampWork[r.frame] = work;
            r.trace[r.frame] = { timingFrameId, false, reset };
            auto* allocator = r.allocators[r.frame].Get();
            RequireGpu(SUCCEEDED(allocator->Reset()), "frame allocator");
            // Discard the previous recording on an SDK retry. The input list
            // and main list share a fenced allocator and record in sequence.
            stagedInputs = false;
            if (stageInputs && work == Work::Evaluate)
            {
                const auto hr = inputBarriers ? inputBarriers->Reset(allocator, nullptr) :
                    device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr, IID_PPV_ARGS(&inputBarriers));
                if (SUCCEEDED(hr))
                {
                    stagedInputs = true;
                    return inputBarriers.Get();
                }
                fog.failed = true;
                Log("DXR input barriers unavailable (0x%08X), keeping probes and fog on direct", unsigned(hr));
            }
            return OpenFrameList();
        }

        ID3D12GraphicsCommandList* OpenFrameList()
        {
            auto& r = *current;
            if (stagedInputs)
                RequireGpu(SUCCEEDED(inputBarriers->Close()), "DXR input barriers");
            RequireGpu(SUCCEEDED(r.list->Reset(r.allocators[r.frame].Get(), nullptr)), "frame list");
            return r.list.Get();
        }

        // The fence the frames' allocators are tracked with
        ID3D12Fence* FrameFence()
        {
            return cpuSync ? localFence.Get() : outputFence.Get();
        }

        void ExecuteFrameLists(Ring& r)
        {
            if (ownRecording && ownValue)
                RequireGpu(SUCCEEDED(r.queue->Wait(ownFence.Get(), ownValue)), "own interpolation wait");
            ID3D12CommandList* prefix[] = { inputBarriers.Get(), r.list.Get() };
            if (!fog.pending)
            {
                if (stagedInputs) r.queue->ExecuteCommandLists(2, prefix);
                else r.queue->ExecuteCommandLists(1, prefix + 1);
                if (splitFrame)
                {
                    ID3D12CommandList* tail[] = { splitList.Get() };
                    r.queue->ExecuteCommandLists(1, tail);
                    splitFrame = false;
                }
                if (ownRecording)
                {
                    RequireGpu(SUCCEEDED(r.queue->Signal(ownFence.Get(), ++ownValue)), "own interpolation signal");
                    ownRecording = false;
                }
                return;
            }

            // UpdateProbes can sample the shared sky map. The game fence
            // covers its copy, but the transition to SRV must also precede ready.
            if (stagedInputs) r.queue->ExecuteCommandLists(1, prefix);
            const auto serial = ++fog.serial;
            RequireGpu(SUCCEEDED(r.queue->Signal(fog.ready.Get(), serial)), "fog inputs");
            RequireGpu(SUCCEEDED(compute.queue->Wait(fog.ready.Get(), serial)), "fog input wait");
            ID3D12CommandList* volume[] = { fog.integrate.Get() };
            compute.queue->ExecuteCommandLists(1, volume);
            RequireGpu(SUCCEEDED(compute.queue->Signal(fog.done.Get(), serial)), "fog complete");
            r.queue->ExecuteCommandLists(1, prefix + 1);
            RequireGpu(SUCCEEDED(r.queue->Wait(fog.done.Get(), serial)), "fog resolve wait");
            ID3D12CommandList* tail[] = { fog.tail.Get() };
            r.queue->ExecuteCommandLists(1, tail);
            if (ownRecording)
            {
                RequireGpu(SUCCEEDED(r.queue->Signal(ownFence.Get(), ++ownValue)), "own interpolation signal");
                ownRecording = false;
            }
            fog.pending = false;
        }

        // A rejected recording never reaches the GPU. Its stamps and
        // optional fog and barrier lists cannot belong to a later submission.
        void DiscardFrame(ID3D12GraphicsCommandList* cmd, const char* stage)
        {
            RequireGpu(SUCCEEDED(cmd->Close()), stage);
            current->stampCounts[current->frame] = 0;
            fog.pending = false;
            splitFrame = false;
            stagedInputs = false;
            ownRecording = false;
        }

        // Wine: runs the frame and waits for it, the game copies the output once Evaluate is answered
        bool SubmitFrameAndWait()
        {
            auto& r = *current;
            ResolveStamps();
            const HRESULT hr = ActiveList(r)->Close();
            if (FAILED(hr))
            {
                Log("CPU sync failed to close %s command list (0x%08X)",
                    r.stampWork[r.frame] == Work::Generate ? "Generate" : "Evaluate", unsigned(hr));
                r.stampCounts[r.frame] = 0;
                return false;
            }
            ExecuteFrameLists(r);
            RequireGpu(SUCCEEDED(r.queue->Signal(localFence.Get(), ++localValue)), "queue submission");
            r.allocatorValues[r.frame] = localValue;
            r.allocatorFences[r.frame] = nullptr;
            RequireGpu(WaitFence(localFence.Get(), localValue, 2000), "CPU sync");
            return true;
        }

        // Both submission paths must consume the game's input even when
        // generation was rejected. Never read timestamps from a discarded list.
        void EnqueueFrame(uint64_t waitValue, bool execute)
        {
            auto& r = *current;
            if (execute) ResolveStamps();
            else r.stampCounts[r.frame] = 0;
            RequireGpu(SUCCEEDED(ActiveList(r)->Close()), "queue submission");
            if (execute && r.trace[r.frame].id) MarkBeforeInput(r);
            RequireGpu(SUCCEEDED(r.queue->Wait(inputFence.Get(), waitValue)), "queue submission");
            if (execute) ExecuteFrameLists(r);
        }

        void SubmitFrame(uint64_t waitValue, uint64_t signalValue, bool execute)
        {
            auto& r = *current;
            EnqueueFrame(waitValue, execute);
            // Serialize signals on the shared output fence, after the work
            // has overlapped. A later signal already queued on this ring
            // includes any earlier dependency on the other ring.
            const auto& other = &r == &direct ? compute : direct;
            if (other.lastSignal > r.lastSignal)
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
            EnqueueFrame(waitValue, execute);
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
            // The next configuration may reuse both timestamp rings with
            // different stages or move generation to another queue.
            gpuStats = {};
            for (auto ring : { &direct, &compute })
            {
                ring->stampCounts.fill(0);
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

        DXGI_QUERY_VIDEO_MEMORY_INFO LocalVideoMemory() const
        {
            ComPtr<IDXGIAdapter3> memory;
            DXGI_QUERY_VIDEO_MEMORY_INFO info{};
            if (!adapter || FAILED(adapter.As(&memory)) ||
                FAILED(memory->QueryVideoMemoryInfo(0,DXGI_MEMORY_SEGMENT_GROUP_LOCAL,&info)))
                return {};
            return info;
        }

        uint64_t ReportVideoMemory(bool report = true) const
        {
            const auto info = LocalVideoMemory();
            if (info.Budget || info.CurrentUsage)
            {
                if (report) Log("DX12 local memory MiB usage %.1f budget %.1f",info.CurrentUsage/1048576.,info.Budget/1048576.);
                if (info.Budget > info.CurrentUsage) return info.Budget - info.CurrentUsage;
            }
            return 0;
        }

        uint64_t AllocationSize(Protocol::Texture index)
        {
            auto& resource = textures[static_cast<size_t>(index)].resource;
            if (!resource)
                return 0;
            auto desc = resource->GetDesc();
            return device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
        }

        // Both endpoints enter and leave in COMMON. A native-size fallback
        // copies directly from Color, bypassing Wine's private output UAV.
        void CopyToShared(ID3D12GraphicsCommandList* cmd, Protocol::Texture index, ID3D12Resource* source,
            UINT activeWidth = 0, UINT activeHeight = 0)
        {
            auto shared = textures[static_cast<size_t>(index)].resource.Get();
            D3D12_RESOURCE_BARRIER barriers[2]{};
            for (auto& barrier : barriers)
            {
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
            }
            barriers[0].Transition.pResource = source;
            barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            barriers[1].Transition.pResource = shared;
            barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            cmd->ResourceBarrier(2, barriers);
            if (activeWidth && activeHeight && !Protocol::IsOutputSize(index))
                Protocol::CopyActiveRegion(cmd,shared,source,Protocol::TextureDimension(index,activeWidth,0),
                    Protocol::TextureDimension(index,activeHeight,0));
            else
                cmd->CopyResource(shared,source);
            for (auto& barrier : barriers)
            {
                barrier.Transition.StateBefore = barrier.Transition.StateAfter;
                barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
            }
            cmd->ResourceBarrier(2, barriers);
        }

        void CopyFromUav(ID3D12GraphicsCommandList* cmd, Protocol::Texture index,
            UINT activeWidth = 0, UINT activeHeight = 0)
        {
            CopyToShared(cmd,index,uavs[static_cast<size_t>(index)].Get(),activeWidth,activeHeight);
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

        struct TextureUse
        {
            Protocol::Texture index;
            bool active;

            TextureUse(Protocol::Texture texture, bool enabled = true) : index(texture), active(enabled) {}
        };

        // The textures of one pass from the common state to their use, or back
        void Transition(ID3D12GraphicsCommandList* cmd, bool toUse, std::initializer_list<TextureUse> indices)
        {
            D3D12_RESOURCE_BARRIER barriers[static_cast<size_t>(Protocol::Texture::Count)];
            UINT count = 0;
            for (auto [index, active] : indices)
            {
                if (!active) continue;
                auto resource = Texture(index);
                if (!resource)
                    continue;
                auto written = index == Protocol::Texture::Output || index == Protocol::Texture::Generated ||
                    index == Protocol::Texture::RtReflection || index == Protocol::Texture::RtGlassReflection;
                auto use = written ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                auto& barrier = barriers[count++];
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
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
        float rasterOffsetX = 0.0f;
        float rasterOffsetY = 0.0f;
        float motionScaleX = 1.0f;
        float motionScaleY = 1.0f;
        float cameraNear = 0.1f;
        float cameraFar = 1000.0f;
        float cameraFovY = 1.0f;
        float frameTimeMs = 16.6f;
        float sharpness = 0.0f;
        bool reset = false;
        bool reactive = false;
        bool partialMotion = false;
        RenderScene::SunShadowInput sunShadow{};
        RenderScene::CasterMotion caster{};
        float casterSunView[4]{};
        bool TracksShadow() const { return sunShadow.moving || caster.hint.Active(); }
        uint64_t frameId = 0;

        // Both SDK passes use the same grid. The motion scratch can be
        // refined in place after upscaling and before generation.
        template<class Inputs>
        void BindTemporalInputs(Device& d, Inputs& in) const
        {
            in.depth = d.Texture(Protocol::Texture::Depth);
            in.motion = motion ? motion : d.Texture(Protocol::Texture::Motion);
            in.renderWidth = width;
            in.renderHeight = height;
            in.jitterX = jitterX;
            in.jitterY = jitterY;
            in.motionScaleX = motionScaleX;
            in.motionScaleY = motionScaleY;
            in.frameTimeMs = frameTimeMs;
            in.cameraNear = cameraNear;
            in.cameraFar = cameraFar;
            in.cameraFovY = cameraFovY;
        }

        RenderScene::DX12::UpscaleInputs ForUpscale(Device& d) const
        {
            RenderScene::DX12::UpscaleInputs in{};
            BindTemporalInputs(d, in);
            in.color = litColor ? litColor : d.Texture(Protocol::Texture::Color);
            in.output = d.Texture(Protocol::Texture::Output);
            in.reactive = mask ? mask : (reactive ? d.Texture(Protocol::Texture::Reactive) : nullptr);
            in.composition = composition;
            in.displayWidth = outputWidth;
            in.displayHeight = outputHeight;
            in.sharpness = sharpness;
            in.reset = reset;
            return in;
        }

        RenderScene::DX12::FrameGenInputs ForGeneration(Device& d, const Protocol::Shared& shared, bool restart) const
        {
            RenderScene::DX12::FrameGenInputs in{};
            BindTemporalInputs(d, in);
            in.frameId = frameId;
            in.reset = restart;
            for (int i = 0; i < 3; ++i)
            {
                in.cameraPosition[i] = shared.CameraPosition[i];
                in.cameraUp[i] = shared.CameraUp[i];
                in.cameraRight[i] = shared.CameraRight[i];
                in.cameraForward[i] = shared.CameraForward[i];
            }
            return in;
        }
    };

    // -----------------------------------------------------------------------------------------------
    #include "upscaleinputs.hpp"

    // -----------------------------------------------------------------------------------------------
    // AMD FSR, through the FidelityFX API runtime supplied by the user

    class FSR
    {
        RenderScene::DX12::FidelityFxRuntime runtime;
        DLL_DIRECTORY_COOKIE providerCookie = nullptr;
        bool providerPathSet = false;
        ffxContext context = nullptr;
        ffxContext frameGeneration = nullptr;
        OwnFrameInterpolation ownInterpolation;
        bool ownFailure = false;
        ID3D12Device* device = nullptr;
        uint32_t displayWidth = 0;
        uint32_t displayHeight = 0;

        // AMD's frame generation swap chain (ConfigureFlags::AmdPacing), while it exists, and what its callback needs
        ffxContext swapChainContext = nullptr;
        RenderScene::SwapChainCadence swapCadence;
        bool variablePacing = false, tuningUnavailable = false;
        FfxApiSwapchainFramePacingTuning pacingTuning[2]{
            {0.1f,0.1f,false,2,false}, {0.1f,0.2f,false,2,false}
        };
        IDXGISwapChain4* amdSwapChain = nullptr;    // the reference is the Display's
        ID3D12Resource* swapChainHudLess = nullptr; // configured for the frame it generates, moved into the read state there
        bool swapChainReset = false;
        int64_t swapChainPairStart = 0;
        bool generationHdr = false;
        float swapChainPeakNits = 0.0f;
        bool swapChainEnabled = false;              // generating, as configured last
        std::atomic<uint32_t> callbackOk{0}, callbackFailed{0};
        std::atomic<uint32_t> callbackSdkReset{0}, callbackFrameReset{0}, callbackExpired{0};
        std::atomic<GenerationDispatch> callbackResult{GenerationDispatch::Skipped};

    public:
        bool available = false;
        bool frameGenerationAvailable = false;
        bool LastGenerationHadFrame = true;
        bool IsOwnInterpolation() const { return bool(ownInterpolation); }
        bool OwnFailed() const { return ownFailure; }

        bool Init(ID3D12Device* d3d, const std::vector<std::wstring>& searchPaths, std::string& message)
        {
            Shutdown();
            device = d3d;
            if (!runtime.Open(searchPaths, Log))
            {
                message = "FSR is not available: no usable FidelityFX runtime";
                return false;
            }

            // Only the dedicated process owns its DLL search path. Keep
            // delayed provider loads working on Windows and Wine.
            const auto& folder = runtime.ProviderDirectory();
            if (!folder.empty())
            {
                providerPathSet = SetDllDirectoryW(folder.c_str()) != FALSE;
                providerCookie = AddDllDirectory(folder.c_str());
                if (!providerPathSet) runtime.LoadAdjacentProviders();
            }
            const auto support = RenderScene::DX12::QueryFidelityFxSupport(runtime.api, device, Log);
            available = support.upscale;
            frameGenerationAvailable = support.generate;
            if (!frameGenerationAvailable)
                Log("Frame generation unavailable: %s", runtime.api.Configure ?
                    "no compatible FidelityFX provider" : "missing ffxConfigure");

            message = available ? "FSR available" : "FSR is not available: the FidelityFX runtime has no upscaler for this GPU";
            if (!available && frameGenerationAvailable)
                Log("Frame generation remains available with a separate upscaler");
            if (available || frameGenerationAvailable) return true;
            Shutdown();
            return false;
        }

        bool Create(uint32_t width, uint32_t height, uint32_t outputWidth, uint32_t outputHeight, bool dynamic)
        {
            Release();

            auto result = RenderScene::DX12::CreateFsrUpscaleContext(runtime.api, device, context,
                width, height, outputWidth, outputHeight, dynamic);
            if (result != FFX_API_RETURN_OK || !context)
            {
                Log("FSR context creation failed: %u", result);
                context = nullptr;
                return false;
            }

            ffxQueryGetProviderVersion provider{};
            provider.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
            if (runtime.api.Query(&context, &provider.header) == FFX_API_RETURN_OK && provider.versionName)
                Log("FSR provider: %s", provider.versionName);
            return true;
        }

        bool Evaluate(ID3D12GraphicsCommandList* cmd, Device& d, const FrameParams& frame)
        {
            if (!context)
                return false;

            auto dispatch = RenderScene::DX12::MakeFsrDispatch(cmd, frame.ForUpscale(d));
            auto result = runtime.api.Dispatch(&context, &dispatch.header);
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
                runtime.api.DestroyContext(&context, nullptr);
            context = nullptr;
        }

        // -------------------------------------------------------------------------------------------
        // Frame generation: the game or the present thread below shows the frames, or AMD's swap chain (AmdPacing), which
        // generates them itself in its Present and paces them

        bool CreateFrameGeneration(uint32_t width, uint32_t height, uint32_t outputWidth, uint32_t outputHeight, bool hdr, bool eightBit, bool async)
        {
            ReleaseFrameGeneration();
            if (!frameGenerationAvailable)
                return false;

            auto result = RenderScene::DX12::CreateFsrFrameGenContext(runtime.api, device, frameGeneration,
                width, height, outputWidth, outputHeight, hdr, eightBit, async);
            if (result != FFX_API_RETURN_OK || !frameGeneration)
            {
                Log("Frame generation context creation failed: %u", result);
                frameGeneration = nullptr;
                return false;
            }
            generationHdr = hdr;
            displayWidth = outputWidth;
            displayHeight = outputHeight;

            ffxQueryGetProviderVersion provider{};
            provider.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
            if (runtime.api.Query(&frameGeneration, &provider.header) == FFX_API_RETURN_OK && provider.versionName)
                Log("Frame generation provider: %s", provider.versionName);
            return true;
        }

        bool CreateOwnInterpolation(uint32_t width, uint32_t height, uint32_t outputWidth, uint32_t outputHeight, bool hdr, bool eightBit)
        {
            ReleaseFrameGeneration();
            if (ownFailure)
                return false;
            OwnFiCreateDescription create{};
            create.device = device;
            create.maxRenderSize = { width, height };
            create.displaySize = { outputWidth, outputHeight };
            create.backBufferFormat = eightBit ? FFX_API_SURFACE_FORMAT_B8G8R8A8_UNORM : FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT;
            create.historyFormat = create.backBufferFormat;
            create.flags = hdr ? (1u << 3) : 0u;
            const auto result = ownInterpolation.Create(create);
            if (result != OwnFiOk)
            {
                ownFailure = true;
                Log("Own interpolation creation failed (%d): falling back to stock frame generation", result);
                return false;
            }
            generationHdr = hdr;
            displayWidth = outputWidth;
            displayHeight = outputHeight;
            Log("Own interpolation ready at %ux%u -> %ux%u", width, height, outputWidth, outputHeight);
            return true;
        }

        bool HasFrameGeneration() const
        {
            return frameGeneration != nullptr || bool(ownInterpolation);
        }

        // The configuration and the preparation of one frame, with its depth and motion vectors. Must come before
        // GenerateFrame of the same frame.
        bool PrepareFrame(ID3D12GraphicsCommandList* cmd, Device& d, const RenderScene::DX12::FrameGenInputs& frame)
        {
            if (ownInterpolation)
            {
                if (ownFailure || !d.RetireOwnWork())
                {
                    ownFailure = true;
                    return false;
                }
                d.MarkOwnRecording();
                OwnFiPrepareDescription prepare{};
                prepare.frameID = frame.frameId;
                prepare.renderSize = { frame.renderWidth, frame.renderHeight };
                prepare.jitter = { frame.jitterX, frame.jitterY };
                prepare.motionVectorScale = { frame.motionScaleX, frame.motionScaleY };
                const auto timing = RenderScene::ResolveTemporalTiming(frame.frameTimeMs, frame.reset);
                prepare.frameTimeDelta = timing.milliseconds;
                prepare.cameraNear = frame.cameraNear;
                prepare.cameraFar = frame.cameraFar;
                prepare.cameraFovAngleVertical = frame.cameraFovY;
                prepare.viewSpaceToMetersFactor = 1.0f;
                for (int i = 0; i < 3; ++i)
                {
                    prepare.cameraPosition[i] = frame.cameraPosition[i];
                    prepare.cameraUp[i] = frame.cameraUp[i];
                    prepare.cameraRight[i] = frame.cameraRight[i];
                    prepare.cameraForward[i] = frame.cameraForward[i];
                }
                prepare.depth = ffxApiGetResourceDX12(frame.depth, FFX_API_RESOURCE_STATE_COMPUTE_READ);
                prepare.motionVectors = ffxApiGetResourceDX12(frame.motion, FFX_API_RESOURCE_STATE_COMPUTE_READ);
                const auto result = ownInterpolation.Prepare(cmd, prepare);
                if (result != OwnFiOk)
                {
                    ownFailure = true;
                    Log("Own interpolation prepare failed (%d)", result);
                    return false;
                }
                return true;
            }
            if (!frameGeneration)
                return false;

            // Written by Generate of this frame, read by its dispatch: the HUD is what differs from Present. AMD's swap chain
            // keeps what the last Present chose: it restarts its present thread on every change.
            auto* hud = d.Texture(Protocol::Texture::HudLess);
            if (!ConfigureGeneration(amdSwapChain ? swapChainEnabled : true, frame.frameId, hud, d.asyncGeneration))
            {
                if (!d.asyncGeneration) return false;
                // Retire any generation already on compute before switching queues.
                RequireGpu(d.Flush(), "switch frame generation to direct");
                d.asyncGeneration = false;
                Log("Async generation configuration rejected, using the direct queue");
                if (!ConfigureGeneration(true, frame.frameId, hud)) return false;
            }

            auto prepare = RenderScene::DX12::MakeFrameGenPrepare(cmd, frame, amdSwapChain);
            auto result = runtime.api.Dispatch(&frameGeneration, &prepare.header);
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
        bool GenerateFrame(ID3D12GraphicsCommandList* cmd, Device& d, uint64_t frameId, bool reset, float maxLuminance)
        {
            if (ownInterpolation)
            {
                if (ownFailure)
                    return false;
                d.MarkOwnRecording();
                OwnFiGenerateDescription gen{};
                gen.frameID = frameId;
                gen.color = ffxApiGetResourceDX12(d.Texture(Protocol::Texture::Present), FFX_API_RESOURCE_STATE_COMPUTE_READ);
                if (auto* hud = d.Texture(Protocol::Texture::HudLess))
                    gen.hudless = ffxApiGetResourceDX12(hud, FFX_API_RESOURCE_STATE_COMPUTE_READ);
                gen.output = ffxApiGetResourceDX12(d.Texture(Protocol::Texture::Generated), FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
                gen.interpolationRect = { 0, 0, int32_t(displayWidth), int32_t(displayHeight) };
                gen.transferFunction = generationHdr ?
                    FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SCRGB : FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
                gen.minMaxLuminance[0] = 0.0f;
                gen.minMaxLuminance[1] = RenderScene::GenerationPeakNits(generationHdr, maxLuminance);
                gen.reset = reset ? 1u : 0u;
                const auto result = ownInterpolation.Generate(cmd, gen);
                LastGenerationHadFrame = (result == OwnFiOk);
                if (result < 0)
                {
                    ownFailure = true;
                    Log("Own interpolation generate failed (%d)", result);
                    return false;
                }
                return true;
            }
            LastGenerationHadFrame = true;
            if (!frameGeneration)
                return false;

            RenderScene::DX12::FrameGenInputs in{};
            in.frameId = frameId;
            in.presentColor = d.Texture(Protocol::Texture::Present);
            in.generatedOutput = d.Texture(Protocol::Texture::Generated);
            in.reset = reset;
            in.maxLuminance = maxLuminance;
            auto dispatch = RenderScene::DX12::MakeFrameGenDispatch(cmd, in, displayWidth, displayHeight, generationHdr);
            auto result = runtime.api.Dispatch(&frameGeneration, &dispatch.header);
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
        bool ConfigureGeneration(bool enabled, uint64_t frameId, ID3D12Resource* hudLess, bool async = false)
        {
            auto configure = RenderScene::DX12::MakeFrameGenConfig(frameId, displayWidth, displayHeight, hudLess,
                amdSwapChain, enabled);
            // AMD Present owns its callback on the direct queue. Manual generation may
            // overlap the next Prepare only with SDK resources indexed by frameID.
            configure.allowAsyncWorkloads = async && !amdSwapChain;
            if (amdSwapChain)
            {
                configure.frameGenerationCallback = GenerateCallback;
                configure.frameGenerationCallbackUserContext = this;
            }
            auto result = runtime.api.Configure(&frameGeneration, &configure.header);
            if (result != FFX_API_RETURN_OK)
            {
                static uint32_t reported = 0;
                if (reported++ < 5)
                    Log("Frame generation configure failed: %u", result);
                return false;
            }
            if (amdSwapChain)
            {
                swapChainHudLess = hudLess;
                swapChainEnabled = enabled;
            }
            return true;
        }

        // Present records generation on the calling thread. Consume its
        // result independently of the 300-frame statistics.
        GenerationDispatch TakeDispatch()
        {
            return callbackResult.exchange(GenerationDispatch::Skipped);
        }

        struct CallbackCounts
        {
            uint32_t ok, failed, sdkReset, frameReset, expired;
            uint32_t Resets() const { return sdkReset + frameReset + expired; }
        };

        CallbackCounts TakeCallbackCounts()
        {
            return { callbackOk.exchange(0), callbackFailed.exchange(0), callbackSdkReset.exchange(0),
                callbackFrameReset.exchange(0), callbackExpired.exchange(0) };
        }

        // AMD's swap chain, inside its Present on the game queue: the frame between the last one and this
        static ffxReturnCode_t GenerateCallback(ffxDispatchDescFrameGeneration* params, void* user)
        {
            auto& f = *static_cast<FSR*>(user);
            // The child swap chain does not inherit the game's HDR metadata.
            RenderScene::DX12::SetFrameGenColor(*params, f.generationHdr, f.swapChainPeakNits);
            // The swap chain can block on latency or an allocator after the
            // game submits. Make the final decision when recording the SDK work.
            // Attribute each reset to the first condition that required it.
            const bool sdkReset = params->reset;
            const bool frameReset = std::exchange(f.swapChainReset, false);
            params->reset = sdkReset || frameReset || PairExpired(f.swapChainPairStart);
            auto cmd = static_cast<ID3D12GraphicsCommandList*>(params->commandList);
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition.pResource = f.swapChainHudLess;
            barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            if (f.swapChainHudLess)
                cmd->ResourceBarrier(1, &barrier);
            const bool reset = params->reset;
            auto result = f.runtime.api.Dispatch(&f.frameGeneration, &params->header);
            if (result != FFX_API_RETURN_OK)
            {
                ++f.callbackFailed;
                f.callbackResult = GenerationDispatch::Failed;
            }
            else
            {
                if (sdkReset) ++f.callbackSdkReset;
                else if (frameReset) ++f.callbackFrameReset;
                else if (reset) ++f.callbackExpired;
                else ++f.callbackOk;
                if (f.callbackResult != GenerationDispatch::Failed)
                    f.callbackResult = reset ? GenerationDispatch::Reset : GenerationDispatch::Interpolated;
            }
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
            // SDK 2.4 starts a new major version at patch zero. Keep the
            // supported 3.1 descriptors explicit for older providers.
            constexpr uint32_t versions[] = {
                FFX_FRAMEGENERATION_SWAPCHAIN_DX12_VERSION,
                FFX_FRAMEGENERATION_SWAPCHAIN_DX12_MAKE_VERSION(3, 1, 7),
                FFX_FRAMEGENERATION_SWAPCHAIN_DX12_MAKE_VERSION(3, 1, 6),
                FFX_FRAMEGENERATION_SWAPCHAIN_DX12_MAKE_VERSION(3, 1, 5)
            };
            ffxReturnCode_t result = FFX_API_RETURN_ERROR_PARAMETER;
            for (const auto candidate : versions)
            {
                version.version = candidate;
                result = runtime.api.CreateContext(&swapChainContext, &create.header, nullptr);
                if (result == FFX_API_RETURN_OK && created && swapChainContext)
                {
                    Log("AMD's frame generation swap chain, requested API %u.%u.%u",
                        candidate >> 22, (candidate >> 12) & 0x3ffu, candidate & 0xfffu);
                    break;
                }
                if (created || swapChainContext || !RenderScene::DX12::CanRetryFidelityFxVersion(result))
                    break;
            }
            ComPtr<IDXGISwapChain4> swapChain;
            if (result != FFX_API_RETURN_OK || !created || !swapChainContext)
            {
                Log("AMD's frame generation swap chain could not be made: %u", result);
                if (result == FFX_API_RETURN_OK)
                {
                    if (created) created->Release();
                    DestroySwapChain();
                }
                swapChainContext = nullptr;
                return swapChain;
            }
            // The context keeps a reference of its own
            swapChain.Attach(created);
            amdSwapChain = created;
            swapCadence = {};
            variablePacing = tuningUnavailable = false;
            return swapChain;
        }

        void FinishSwapChainFrame(int64_t acquire, int64_t acquired, int64_t present, int64_t returned)
        {
            swapCadence.FinishPair(acquire,acquired,present,returned);
        }

        const char* PacingMode() const
        {
            return tuningUnavailable ? "provider controlled" : variablePacing ? "adaptive variance 0.2" : "default variance";
        }

        void SetSwapChainFrame(bool reset, float peakNits, int64_t pairStart)
        {
            swapChainReset = reset;
            swapChainPairStart = pairStart;
            swapChainPeakNits = peakNits;
            if (!swapChainContext || tuningUnavailable) return;
            const bool variable = swapCadence.Advance(pairStart,Win32FrameClock::Frequency(),reset);
            if (variable == variablePacing) return;
            // No host sleep on this path. Keep the provider's default
            // safety margin and spin policy, including after a camera cut.
            ffxConfigureDescFrameGenerationSwapChainKeyValueDX12 tuning{};
            tuning.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_KEYVALUE_DX12;
            tuning.key = FFX_API_CONFIGURE_FG_SWAPCHAIN_KEY_FRAMEPACINGTUNING;
            tuning.ptr = &pacingTuning[unsigned(variable)];
            const auto result = runtime.api.Configure(&swapChainContext,&tuning.header);
            if (result == FFX_API_RETURN_OK)
                variablePacing = variable;
            else
            {
                tuningUnavailable = true;
                Log("AMD swap chain pacing tuning unavailable (%u), keeping provider settings",result);
            }
        }

        // Detach the callback before its generation context goes away.
        // Never reuse a chain if the SDK could not confirm detachment.
        bool StopSwapChainGeneration()
        {
            if (!amdSwapChain || !swapChainContext) return false;
            bool detached = true;
            if (frameGeneration)
            {
                auto configure = RenderScene::DX12::MakeFrameGenConfig(0, displayWidth, displayHeight, nullptr,
                    amdSwapChain, false);
                const auto result = runtime.api.Configure(&frameGeneration, &configure.header);
                detached = result == FFX_API_RETURN_OK;
                if (!detached) Log("AMD swap chain callback detach failed (%u), discarding the chain", result);
            }
            ffxDispatchDescFrameGenerationSwapChainWaitForPresentsDX12 wait{};
            wait.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12;
            const auto result = runtime.api.Dispatch(&swapChainContext, &wait.header);
            if (result != FFX_API_RETURN_OK)
            {
                Log("AMD swap chain wait failed (%u), discarding the chain", result);
                return false;
            }
            swapChainHudLess = nullptr;
            swapChainEnabled = swapChainReset = false;
            swapChainPairStart = 0;
            swapChainPeakNits = 0.0f;
            callbackResult = GenerationDispatch::Skipped;
            return detached;
        }

        // After the Display let its reference go
        void DestroySwapChain()
        {
            if (swapChainContext)
                runtime.api.DestroyContext(&swapChainContext, nullptr);
            swapChainContext = nullptr;
            amdSwapChain = nullptr;
            swapChainHudLess = nullptr;
            swapChainEnabled = swapChainReset = false;
            swapChainPairStart = 0;
            swapChainPeakNits = 0.0f;
            callbackResult = GenerationDispatch::Skipped;
            TakeCallbackCounts();
        }

        // Display::Unbind has drained the previous configuration. A new
        // context that failed during setup was never used by Present.
        void ReleaseFrameGeneration()
        {
            ownInterpolation.Destroy();
            if (frameGeneration)
                runtime.api.DestroyContext(&frameGeneration, nullptr);
            frameGeneration = nullptr;
        }

        void Shutdown()
        {
            ReleaseFrameGeneration();
            DestroySwapChain();
            Release();
            runtime.Close();
            if (providerCookie) RemoveDllDirectory(providerCookie);
            if (providerPathSet) SetDllDirectoryW(nullptr);
            providerCookie = nullptr;
            providerPathSet = false;
            available = frameGenerationAvailable = false;
            device = nullptr;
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
        // CreateWindowEx can block on the parent process. An abandoned
        // attempt must never publish into a later Display configuration.
        struct WindowTask
        {
            HWND parent = nullptr;
            HWND child = nullptr;
            DWORD error = ERROR_SUCCESS;
            HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);

            ~WindowTask()
            {
                if (ready) CloseHandle(ready);
                if (stop) CloseHandle(stop);
            }
        };
        std::shared_ptr<WindowTask> windowTask;
        std::thread windowThread;
        HWND parent = nullptr;

        FSR* amd = nullptr;                     // AMD's swap chain, made by it
        ID3D12CommandQueue* gameQueue = nullptr; // with it: where the frames are copied and generated

        static constexpr uint32_t BufferCount = 3;
        std::array<ComPtr<ID3D12Resource>, BufferCount> buffers;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        bool tearing = false;
        HANDLE latency = nullptr;
        RenderScene::LatencySlot latencySlot = RenderScene::LatencySlot::Waiting;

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
            uint32_t visibility = 0;        // Hide invalidates all jobs posted before it
            int64_t pairStart = 0;         // Evaluate arrival, for expiry and pacing
            int64_t preparedAt = 0;        // SDK Prepare completion, for diagnostics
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
        // Updated under mutex with the queue. The final pacing spin needs
        // only a hint to stop waiting and never inspects the queue itself.
        std::atomic<bool> interruptPacing{false};
        bool stopping = false;
        bool busy = false;
        std::atomic<bool> failed{false};
        std::atomic<uint32_t> visibility{0};
        bool showRequested = false;          // SW_HIDE may still be pending on the window thread

        // Pacing, the present thread's
        RenderScene::PresentationCadence cadence;
        RenderScene::RefreshGrid refreshGrid;
        CpuInterval untilShow;

        // Logged every 300 frames
        struct Stats
        {
            RenderScene::PresentationIntervals intervals;
            int64_t lastReturn = 0;
            RenderScene::DisplayBreakdown displayTimes;
            uint32_t frames = 0, generated = 0, expired = 0, cut = 0, amdRequested = 0;
            uint32_t calls = 0, latencyTimeouts = 0, skippedForLatency = 0, latencyFailures = 0;
            double presentMs = 0.0, presentMax = 0.0, latencyMs = 0.0;
            double gapMs = 0.0, beforePacingMs = 0.0;
            RenderScene::PresentationError error;
            RenderScene::PresentationBalance balance;
            double AveragePresentMs() const { return calls ? presentMs / calls : 0.0; }

            void NextReport()
            {
                if (intervals.samples)
                {
                    const auto tail = intervals.Percentiles();
                    Log("Rendered Present intervals: p95 %.2f ms, p99 %.2f ms, >=50 ms %u, >=100 ms %u, "
                        "mean absolute change %.2f ms, jumps >10 ms %u/%u (excludes gaps >=250 ms and hidden frames)",
                        tail.p95,tail.p99,intervals.over50,intervals.over100,
                        intervals.pairs ? intervals.differences/intervals.pairs : 0.0,intervals.jumps,intervals.pairs);
                }
                *this = Stats{intervals.NextReport(),lastReturn};
            }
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

        static void WindowThread(std::shared_ptr<WindowTask> task)
        {
            WNDCLASSEXW windowClass{ sizeof(windowClass) };
            windowClass.lpfnWndProc = WindowProc;
            windowClass.hInstance = GetModuleHandleW(nullptr);
            windowClass.lpszClassName = L"GTAIV.EFLC.FusionFix.Present";
            RegisterClassExW(&windowClass);

            RECT client{};
            GetClientRect(task->parent, &client);
            if (WaitForSingleObject(task->stop, 0) != WAIT_TIMEOUT) return;
            task->child = CreateWindowExW(WS_EX_NOPARENTNOTIFY | WS_EX_TRANSPARENT | WS_EX_NOREDIRECTIONBITMAP, windowClass.lpszClassName, L"",
                WS_CHILD | WS_DISABLED | WS_CLIPSIBLINGS, 0, 0, std::max<LONG>(client.right, 1), std::max<LONG>(client.bottom, 1), task->parent, nullptr,
                windowClass.hInstance, nullptr);
            if (!task->child) task->error = GetLastError();
            SetEvent(task->ready);
            if (!task->child) return;

            // Cancellation also works before the thread has a message queue.
            while (MsgWaitForMultipleObjectsEx(1, &task->stop, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE) == WAIT_OBJECT_0 + 1)
            {
                MSG message;
                if (!PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) continue;
                if (message.message == WM_QUIT) return;
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
            DestroyWindow(task->child);
        }

        bool StartWindow(HWND gameWindow)
        {
            windowTask = std::make_shared<WindowTask>();
            windowTask->parent = gameWindow;
            if (!windowTask->ready || !windowTask->stop) return false;
            try
            {
                windowThread = std::thread(WindowThread, windowTask);
            }
            catch (const std::system_error& error)
            {
                Log("Present: window thread failed: %s", error.what());
                return false;
            }
            if (WaitForSingleObject(windowTask->ready, 5000) != WAIT_OBJECT_0)
            {
                Log("Present: child window did not become ready");
                return false;
            }
            if (!windowTask->child)
            {
                Log("Present: child window creation failed: error %lu", windowTask->error);
                return false;
            }
            parent = gameWindow;
            window = windowTask->child;
            return true;
        }

        void WaitLocal(uint64_t value, DWORD timeout, bool* pending = nullptr)
        {
            if (!value) return;
            RequireGpu(D3D12Sync::WaitForFence(fence.Get(), value, fenceEvent, timeout, pending), "present fence");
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

        // Acquire once per Present. Select the image after both waits so a
        // stale interpolation can yield its slot to the rendered frame.
        bool AcquireSlot()
        {
            using RenderScene::LatencySlot;
            bool onTime = true;
            // Hide can cancel a job during either wait. Keep a successful
            // latency wait for the next Present on this swap chain.
            if (latency && latencySlot == LatencySlot::Waiting)
            {
                const auto start = FrameQpc();
                // This worker owns no window message loop. An alertable
                // wakeup is not a swap-chain signal.
                const auto result = WaitForSingleObject(latency, 100);
                const DWORD error = result == WAIT_FAILED ? GetLastError() : ERROR_INVALID_DATA;
                stats.latencyMs += Win32FrameClock::Milliseconds(FrameQpc() - start);
                latencySlot = RenderScene::AfterLatencyWait(result == WAIT_OBJECT_0, result == WAIT_TIMEOUT);
                onTime = latencySlot == LatencySlot::Acquired;
                stats.latencyTimeouts += result == WAIT_TIMEOUT;
                if (latencySlot == LatencySlot::Unavailable)
                {
                    if (error == ERROR_INVALID_HANDLE) latency = nullptr;
                    ++stats.latencyFailures;
                    Log("Present latency wait failed (error %lu), using clock pacing until swap chain recreation", error);
                }
            }
            allocatorIndex = (allocatorIndex + 1) % Lists;
            WaitLocal(allocatorValues[allocatorIndex], 1000);
            return onTime;
        }

        struct Flip
        {
            uint64_t copied;
            int64_t presentStart, returned;
        };

        // source into the next back buffer once waitFence reaches waitValue, then presented; signalFence reaches
        // signalValue after the copy. A null waitFence means the preceding
        // copy on this queue already waited for the same frame.
        Flip Show(const Job& job, ID3D12Resource* source, ID3D12Fence* waitFence, uint64_t waitValue,
            ID3D12Fence* signalFence, uint64_t signalValue)
        {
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
            if (waitFence)
                RequireGpu(SUCCEEDED(q->Wait(waitFence, waitValue)), "queue submission");
            ID3D12CommandList* lists[] = { list.Get() };
            q->ExecuteCommandLists(1, lists);
            // AMD's swap chain still reads the frame before the HUD in its Present
            if (signalFence && !amd)
                RequireGpu(SUCCEEDED(q->Signal(signalFence, signalValue)), "queue submission");
            RequireGpu(SUCCEEDED(q->Signal(fence.Get(), ++fenceValue)), "queue submission");
            allocatorValues[allocatorIndex] = fenceValue;
            auto copied = fenceValue;

            const auto start = FrameQpc();
            if (latencySlot == RenderScene::LatencySlot::Acquired) latencySlot = RenderScene::LatencySlot::Waiting;
            auto hr = swapChain->Present(job.syncInterval, job.syncInterval == 0 && tearing ? DXGI_PRESENT_ALLOW_TEARING : 0);
            const auto returned = FrameQpc();
            if (signalFence && amd)
                RequireGpu(SUCCEEDED(q->Signal(signalFence, signalValue)), "queue submission");
            const double ms = Win32FrameClock::Milliseconds(returned - start);
            ++stats.calls;
            // A status such as DXGI_STATUS_OCCLUDED must break the
            // interval, including across two successful rendered calls.
            const auto presented = hr == S_OK ? start : 0;
            const auto frequency = Win32FrameClock::Frequency();
            if (hr == S_OK && !amd)
            {
                DXGI_FRAME_STATISTICS fs{};
                if (SUCCEEDED(swapChain->GetFrameStatistics(&fs)))
                    refreshGrid.Observe(fs.SyncQPCTime.QuadPart, fs.SyncRefreshCount, frequency);
            }
            stats.intervals.Record(presented,frequency,job.visibility,source == presentTexture);
            if (!amd) cadence.FinishFlip(job.pairStart,presented,returned,frequency);
            stats.presentMs += ms;
            stats.presentMax = std::max(stats.presentMax, ms);
            if (FAILED(hr) && !failed.exchange(true))
            {
                Log("Present failed: 0x%08X, returning presentation to the game", static_cast<uint32_t>(hr));
                Hide();
            }
            // Shown with its first frame, and again after Hide with the next Present: not by one queued before Hide
            if (SUCCEEDED(hr))
            {
                std::lock_guard lock(mutex);
                if (job.visibility == visibility.load() && (showRequested || !IsWindowVisible(window)))
                {
                    ShowWindowAsync(window, SW_SHOWNA);
                    showRequested = false;
                }
            }
            // The first Present can block on a queue or a vblank. Keep its
            // entry time separate from the later point used to pace the pair.
            return {copied, presented, returned};
        }

        // A cancelled job still owns its inputs. Once the generated copy
        // has been submitted, queue order already covers the producer.
        bool RetireIfStale(const Job& job, ID3D12Fence* readyFence = nullptr, uint64_t readyValue = 0)
        {
            if (job.visibility == visibility.load() && !failed.load() && swapChain && presentTexture)
                return false;

            if (readyFence)
                RequireGpu(SUCCEEDED(queue->Wait(readyFence, readyValue)), "wait for cancelled frame");
            RequireGpu(SUCCEEDED(queue->Signal(presentFence, job.presentValue)), "release cancelled frame");
            cadence = {};
            refreshGrid.Reset();
            return true;
        }

        // Return false if the next frame interrupts the remaining delay.
        bool WaitForPresentationDelay(double aim, int64_t pairStart, int64_t generated, int64_t lateCopy, int64_t frequency)
        {
            const auto acquired = FrameQpc();
            const double delay = RenderScene::RemainingPresentationDelay(aim,pairStart,generated,lateCopy,acquired,frequency);
            if (delay <= 0.0) return true;
            const auto elapsed = [&] { return Win32FrameClock::Milliseconds(FrameQpc() - acquired); };
            const auto interrupted = [&] { return interruptPacing.load(std::memory_order_relaxed); };
            if (delay > 1.5)
            {
                std::unique_lock lock(mutex);
                const auto remaining = delay - elapsed();
                if (remaining > 1.5 && changed.wait_for(lock,
                    std::chrono::microseconds(static_cast<int64_t>((remaining - 1.0) * 1000.0)), interrupted))
                    return false;
            }
            // Do not contend with Post for the mutex in the last millisecond.
            while (elapsed() < delay)
            {
                if (interrupted()) return false;
                YieldProcessor();
            }
            return true;
        }

        void Process(const Job& job)
        {
            // SubmitGenerated waits for this job's input even when the SDK
            // rejects generation. Its signal covers both dependencies.
            auto* readyFence = job.generatedValue ? generatedFence : inputFence;
            const auto readyValue = job.generatedValue ? job.generatedValue : job.inputValue;
            if (RetireIfStale(job, readyFence, readyValue)) return;
            FollowParent();

            cadence.Advance(job.arrived.QuadPart,Win32FrameClock::Frequency(),job.reset);
            const double frameMs = cadence.milliseconds;
            untilShow.Record("Prepare to display processing", job.preparedAt);
            const bool onTime = AcquireSlot();
            if (RetireIfStale(job, readyFence, readyValue)) return;
            const bool interpolate = job.showGenerated && generatedTexture && frameMs > 0.0;
            const auto action = RenderScene::PlanPair(interpolate,!onTime,interpolate && PairExpired(job.pairStart));
            if (action == RenderScene::PairAction::Expired || !onTime)
            {
                stats.expired += action == RenderScene::PairAction::Expired;
                stats.skippedForLatency += action == RenderScene::PairAction::LatencyMiss;
                cadence = {};
            }
            if (action == RenderScene::PairAction::Interpolate)
            {
                const auto previous = stats.intervals.visibility == job.visibility ? stats.intervals.last : 0;
                const auto generated = Show(job, generatedTexture, readyFence, readyValue, nullptr, 0);
                if (RetireIfStale(job)) return;
                const auto frequency = Win32FrameClock::Frequency();
                const auto rawAim = std::clamp(frameMs * job.delay, 0.0, 50.0);
                const auto aim = refreshGrid.AlignDelayMs(rawAim, frameMs, generated.presentStart, frequency, job.syncInterval);
                // Queue order protects both copies. Only pacing needs a CPU
                // wait for the first one, and only while its flip is useful.
                // Show resets cadence on an occluded or stalled flip.
                const bool pace = aim > 0.0 && cadence.milliseconds > 0.0;
                bool cut = pace && interruptPacing.load(std::memory_order_relaxed);
                bool pendingCopy = false;
                if (pace && !cut)
                {
                    WaitLocal(generated.copied, 2000, &pendingCopy);
                    cut = interruptPacing.load(std::memory_order_relaxed);
                }
                const auto shownAt = FrameQpc();
                if (RetireIfStale(job)) return;
                // A latency wait or allocator stall already separates the two
                // presents. Acquire first so the delay includes that time.
                const bool renderedOnTime = AcquireSlot();
                if (!renderedOnTime) cadence = {};
                if (pace && !cut && renderedOnTime)
                {
                    if (RetireIfStale(job)) return;
                    cut = !WaitForPresentationDelay(aim,job.pairStart,generated.presentStart,pendingCopy ? shownAt : 0,frequency);
                }
                if (RetireIfStale(job)) return;
                const auto rendered = Show(job, presentTexture, nullptr, 0, presentFence, job.presentValue);
                if (generated.presentStart && rendered.presentStart >= shownAt && shownAt >= generated.presentStart)
                {
                    // Measure the whole interval between CPU Present calls,
                    // including the generated flip and its copy fence wait.
                    const double gap = Win32FrameClock::Milliseconds(rendered.presentStart - generated.presentStart);
                    ++stats.generated;
                    stats.cut += cut;
                    stats.gapMs += gap;
                    stats.beforePacingMs += Win32FrameClock::Milliseconds(shownAt - generated.presentStart);
                    stats.error.Record(gap,aim);
                    stats.balance.Record(previous,generated.presentStart,rendered.presentStart,frequency);
                }
            }
            else
                Show(job, presentTexture, readyFence, readyValue, presentFence, job.presentValue);

            if (++stats.frames >= 300)
            {
                auto& s = stats;
                Log("Present over %u frames (rendered interval %.2f ms mean, %.2f ms peak, %u samples, %u gaps, sync interval %u): "
                    "%u pairs measured (%u expired), CPU Present gap %.2f ms "
                    "(%.2f before pacing, aimed at %.2f, absolute error %.2f ms, peak %.2f, %u waits interrupted), "
                    "Present %.3f ms of the CPU on average (%.3f at most), "
                    "the latency wait %.3f ms", s.frames, s.intervals.MeanMs(), s.intervals.peakMs, s.intervals.samples,
                    s.intervals.gaps, job.syncInterval, s.generated, s.expired, s.generated ? s.gapMs / s.generated : 0.0,
                    s.generated ? s.beforePacingMs / s.generated : 0.0, s.generated ? s.error.targetMs / s.generated : 0.0,
                    s.generated ? s.error.absoluteMs / s.generated : 0.0, s.error.peakMs, s.cut, s.AveragePresentMs(), s.presentMax,
                    s.calls ? s.latencyMs / s.calls : 0.0);
                if (s.latencyTimeouts || s.latencyFailures)
                    Log("Present latency: %u waits timed out, %u failed, %u generated frames skipped",
                        s.latencyTimeouts, s.latencyFailures, s.skippedForLatency);
                if (refreshGrid.locked)
                    Log("Present refresh grid: %.2f Hz (%s)",
                        refreshGrid.RefreshHz(Win32FrameClock::Frequency()),
                        refreshGrid.variable ? "VRR" : "fixed");
                const auto& b = s.balance;
                if (b.samples)
                    Log("Manual rendered to generated Present: %.2f ms (peak %.2f, %u measured), back to rendered %.2f ms, "
                        "absolute gap difference %.2f ms (peak %.2f)",
                        b.firstMs / b.samples, b.firstPeakMs, b.samples,
                        b.secondMs / b.samples, b.differenceMs / b.samples, b.peakDifferenceMs);
                s.NextReport();
            }
        }

    public:
        // Never Present with a rejected configuration. The previous callback
        // may still reference a HUD-less frame that the game did not submit.
        void RejectAmd(const Job& job)
        {
            RequireGpu(SUCCEEDED(gameQueue->Wait(inputFence, job.inputValue)), "queue submission");
            RequireGpu(SUCCEEDED(gameQueue->Signal(presentFence, job.presentValue)), "queue submission");
            failed.store(true);
            Log("AMD presentation unavailable, returning presentation to the game");
        }

        // AmdPacing: the frame shown on the calling thread, generated before it by the swap chain when generated is set
        void ShowAmd(Job job, bool generated)
        {
            if (!swapChain || !presentTexture)
            {
                RejectAmd(job);
                return;
            }
            job.visibility = visibility.load();
            FollowParent();
            untilShow.Record("Prepare to AMD display processing", job.preparedAt);
            const auto prior = stats.intervals.visibility == job.visibility ? stats.intervals.last : 0;
            const auto acquire = FrameQpc();
            AcquireSlot();
            const auto acquired = FrameQpc();
            const auto flip = Show(job, presentTexture, inputFence, job.inputValue, presentFence, job.presentValue);
            amd->FinishSwapChainFrame(acquire,acquired,generated ? flip.presentStart : 0,flip.returned);
            if (generated && !job.reset)
                stats.displayTimes.Record(prior,stats.lastReturn,job.pairStart,job.preparedAt,
                    acquire,acquired,flip.presentStart,Win32FrameClock::Frequency());
            stats.lastReturn = flip.returned;
            stats.amdRequested += generated;
            if (++stats.frames >= 300)
            {
                auto& s = stats;
                const auto calls = amd->TakeCallbackCounts();
                Log("AMD swap chain pacing: %s",amd->PacingMode());
                const auto& d = s.displayTimes;
                if (d.samples)
                    Log("AMD visible CPU intervals: %u/%u >=50 ms, longest by stage (previous Present %u, "
                        "before Evaluate %u, to Prepare %u, submission %u, slot %u), peak %.2f ms "
                        "(%.2f + %.2f + %.2f + %.2f + %.2f)",d.slow,d.samples,d.longest[0],d.longest[1],
                        d.longest[2],d.longest[3],d.longest[4],d.peakMs,d.peak[0],d.peak[1],d.peak[2],d.peak[3],d.peak[4]);
                Log("Present over %u frames through AMD's swap chain (rendered interval %.2f ms mean, %.2f ms peak, "
                    "%u samples, %u gaps, sync interval %u): %u generation requests accepted, SDK dispatches %u successful, "
                    "%u reset, %u failed, Present %.3f ms of the CPU on average (%.3f at most), "
                    "resets by reason (SDK %u, submitted frame %u, expired in callback %u), SDK generation GPU time unavailable",
                    s.frames, s.intervals.MeanMs(), s.intervals.peakMs, s.intervals.samples, s.intervals.gaps,
                    job.syncInterval, s.amdRequested, calls.ok, calls.Resets(), calls.failed, s.AveragePresentMs(), s.presentMax,
                    calls.sdkReset, calls.frameReset, calls.expired);
                s.NextReport();
            }
        }

        bool Failed() const { return failed.load(); }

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
                    interruptPacing.store(stopping || !jobs.empty(), std::memory_order_relaxed);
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
            D3D12_COMMAND_QUEUE_DESC queueDesc{};
            queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            if (FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue))))
                return false;
            for (auto& allocator : allocators)
                if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))))
                    return false;
            if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[0].Get(), nullptr, IID_PPV_ARGS(&list))))
                return false;
            list->SetName(L"HelperPresent");
            if (FAILED(list->Close())) return false;
            if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
                return false;
            fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!fenceEvent) return false;
            thread = std::thread([this] { Run(); });
            return true;
        }

        void ReleaseSwapChain()
        {
            for (auto& buffer : buffers)
                buffer.Reset();
            if (latency)
                CloseHandle(latency);
            latency = nullptr;
            latencySlot = RenderScene::LatencySlot::Waiting;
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
            if (window && (parent != gameWindow || !IsWindow(window) ||
                WaitForSingleObject(windowThread.native_handle(), 0) != WAIT_TIMEOUT))
                Release();
            if (failed.exchange(false)) ReleaseSwapChain();
            if (!queue && !CreateQueue(d3d))
            {
                queue.Reset();
                Release();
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
                if (!StartWindow(gameWindow))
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
            const HRESULT colorSpace = hdr ? swapChain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709) : S_OK;
            if (FAILED(colorSpace))
                Log("Present: SetColorSpace1 failed (0x%08X), keeping the FP16 swap chain default", static_cast<uint32_t>(colorSpace));
            if (!amd)
            {
                // Two frames queued: the generated and the rendered one
                const HRESULT limit = swapChain->SetMaximumFrameLatency(2);
                if (FAILED(limit))
                    Log("Present latency limit unavailable (0x%08X), keeping swap chain default", static_cast<uint32_t>(limit));
                latency = swapChain->GetFrameLatencyWaitableObject();
                if (!latency) Log("Present latency wait unavailable, using clock pacing");
            }
            for (uint32_t i = 0; i < BufferCount; ++i)
            {
                if (FAILED(swapChain->GetBuffer(i, IID_PPV_ARGS(&buffers[i]))) || !buffers[i])
                {
                    ReleaseSwapChain();
                    return false;
                }
            }
            width = w;
            height = h;
            format = f;
            Log("Present: %sswap chain %ux%u, format %d%s%s", amd ? "AMD's frame generation " : "", w, h, int(f), hdr && SUCCEEDED(colorSpace) ? ", scRGB" : "",
                tearing ? ", tearing allowed" : "");
            return true;
        }

        // The textures and fences the frames come with, while they exist; null ones at release
        void Bind(ID3D12Resource* present, ID3D12Resource* generated, ID3D12Fence* input, ID3D12Fence* presentDone, ID3D12Fence* generatedDone)
        {
            // Bind runs after draining the preceding configuration. Keep the
            // two presentation modes and their timing windows separate.
            stats = {};
            cadence = {};
            untilShow = {};
            if (amd) amd->TakeCallbackCounts();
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
            job.arrived = Win32FrameClock::Now();
            {
                std::lock_guard lock(mutex);
                job.visibility = visibility.load();
                jobs.push_back(job);
                interruptPacing.store(true, std::memory_order_relaxed);
            }
            changed.notify_all();
        }

        // All presentation work belongs to one binding. Retire it once,
        // before any frame-generation context or shared texture is freed.
        void Unbind()
        {
            if (!Ready()) return;
            Hide();
            {
                std::unique_lock lock(mutex);
                RequireGpu(changed.wait_for(lock, std::chrono::seconds(2), [&] { return jobs.empty() && !busy; }), "present drain");
            }
            const bool reusable = !amd || amd->StopSwapChainGeneration();
            RequireGpu(SUCCEEDED((amd ? gameQueue : queue.Get())->Signal(fence.Get(), ++fenceValue)), "queue submission");
            WaitLocal(fenceValue, 2000);
            Bind(nullptr, nullptr, nullptr, nullptr, nullptr);
            if (!reusable) ReleaseSwapChain();
        }

        void Release()
        {
            Unbind();
            if (thread.joinable())
            {
                {
                    std::lock_guard lock(mutex);
                    stopping = true;
                    interruptPacing.store(true, std::memory_order_relaxed);
                }
                changed.notify_all();
                thread.join();
            }
            stopping = false;
            if (fenceEvent) CloseHandle(fenceEvent);
            fenceEvent = nullptr;
            queue.Reset();
            fence.Reset();
            list.Reset();
            for (auto& allocator : allocators) allocator.Reset();
            allocatorValues.fill(0);
            ReleaseSwapChain();
            if (windowThread.joinable())
            {
                SetEvent(windowTask->stop);
                if (WaitForSingleObject(windowThread.native_handle(), 2000) == WAIT_OBJECT_0)
                    windowThread.join();
                else
                {
                    // The worker retains only its own task, including the
                    // stop event it will observe once CreateWindowEx returns.
                    Log("Present: window close delayed, retiring independently");
                    windowThread.detach();
                }
            }
            windowTask.reset();
            window = nullptr;
            parent = nullptr;
        }

        // The game presents itself (Hide): the window's show and hide messages are posted in this order under the lock
        void Hide()
        {
            {
                std::lock_guard lock(mutex);
                ++visibility;
                interruptPacing.store(true, std::memory_order_relaxed);
                showRequested = true;
                if (window)
                    ShowWindowAsync(window, SW_HIDE);
            }
            changed.notify_all();
        }

        // Without the presentation: drained, hidden, its swap chain released
        void Stop()
        {
            Unbind();
            ReleaseSwapChain();
        }
    };

    // -----------------------------------------------------------------------------------------------


    class Helper
    {
        Connection connection;
        Device device;
        UpscaleInputs inputs;
        GtaIV::SceneSource gameScene;
        uint32_t capturedEpoch = 0;
        RenderScene::DX12::Renderer<Device::Frames> renderer;
        bool rayTracingFailed = false;
        RenderScene::DX12::DlssRuntime dlss;
        RenderScene::DX12::DlssNrRuntime nr;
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
            const auto stopStart = GetTickCount64();
            display.Unbind();
            const auto presentDone = GetTickCount64();
            RequireGpu(device.Flush(), "queue drain");
            const auto queuesDone = GetTickCount64();
            dlss.Release();
            fsr.Release();
            fsr.ReleaseFrameGeneration();
            nr.Release();
            inputs = {};
            renderer.InvalidateHistory();
            device.ReleaseTextures();
            backend = Protocol::Backend::None;

            width = shared.Width;
            height = shared.Height;
            flags = shared.Flags;
            preparation = {};
            generationStats = {};
            hitches = {};
            untilGenerate = {};
            untilPresent = {};
            pairStart = preparedAt = 0;
            OpenGameFence();
            const auto contextsDone = GetTickCount64();
            const auto releaseUnusedRayTracing = [&]
            {
                if (!(flags & Protocol::ConfigureFlags::RayTracingScene))
                {
                    renderer.ReleaseRayTracing(Log,renderer.SceneFence() ? device.ReportVideoMemory() : 0);
                    gameScene.Reset();
                    capturedEpoch = 0;
                    rayTracingFailed = false;
                }
                else if (!(flags & Protocol::ConfigureFlags::RayTracingReflections))
                    renderer.ReleaseRayTracingPasses();
            };
            releaseUnusedRayTracing();
            const auto releaseDone = GetTickCount64();
            Log("Configure teardown %llu ms (presentation %llu, queues %llu, contexts and textures %llu, DXR %llu)",
                releaseDone-stopStart,presentDone-stopStart,queuesDone-presentDone,contextsDone-queuesDone,releaseDone-contextsDone);
            if (shared.ConfigureBackend == Protocol::Backend::None)
            {
                display.Stop();
                device.asyncGeneration = false;
                dxrStartup = DxrStartup::Ready;
                logFirstDxrEvaluate = false;
                connection.Message("Local rendering, released helper targets and contexts");
                device.ReportVideoMemory();
                return true;
            }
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

            const bool world = !(flags & Protocol::ConfigureFlags::OmitWorldReflections);
            if (flags & Protocol::ConfigureFlags::RayTracingReflections)
                renderer.TrimTargets(maxWidth, maxHeight, world);
            using T = Protocol::Texture;
            if (!device.CreateTexture(T::Color, maxWidth, maxHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, false) ||
                !device.CreateTexture(T::Depth, maxWidth, maxHeight, DXGI_FORMAT_R32_FLOAT, false) ||
                !device.CreateTexture(T::Motion, maxWidth, maxHeight, DXGI_FORMAT_R16G16_FLOAT, false) ||
                (!Protocol::MayOmitReactive(shared.ConfigureBackend, flags) &&
                    !device.CreateTexture(T::Reactive, maxWidth, maxHeight, DXGI_FORMAT_R16_FLOAT, false)) ||
                !device.CreateTexture(T::Output, outputWidth, outputHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, true) ||
                (!device.wine && !device.CreateSharedFences()))
            {
                connection.Message("Shared textures could not be created");
                return false;
            }
            if (flags & Protocol::ConfigureFlags::RayTracingReflections)
            {
                const uint32_t ssrW = Protocol::TextureDimension(T::RtSsr,maxWidth,outputWidth);
                const uint32_t ssrH = Protocol::TextureDimension(T::RtSsr,maxHeight,outputHeight);
                if (!device.CreateTexture(T::RtNormal, maxWidth, maxHeight, DXGI_FORMAT_B8G8R8A8_UNORM, false) ||
                    !device.CreateTexture(T::RtSpecular, maxWidth, maxHeight, DXGI_FORMAT_B8G8R8A8_UNORM, false) ||
                    (world && !device.CreateTexture(T::RtReflection, maxWidth, maxHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, true)))
                {
                    Log("DXR shared textures could not be created at %ux%u", maxWidth, maxHeight);
                    device.ReleaseTexture(T::RtNormal);
                    device.ReleaseTexture(T::RtSpecular);
                    device.ReleaseTexture(T::RtReflection);
                    flags &= ~Protocol::ConfigureFlags::RayTargets;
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
                    if (world && !device.CreateTexture(T::RtSsr, ssrW, ssrH, DXGI_FORMAT_R16G16B16A16_FLOAT, false))
                    {
                        device.ReleaseTexture(T::RtSsr);
                        Log("DXR SSR mask unavailable, tracing without screen coverage");
                    }
                    if (world && !device.CreateTexture(T::RtEnvironment, Protocol::EnvironmentSide, Protocol::EnvironmentSide,
                        DXGI_FORMAT_R16G16B16A16_FLOAT, false))
                    {
                        device.ReleaseTexture(T::RtEnvironment);
                        Log("DXR environment unavailable, keeping full reflection rays");
                    }
                    if (!(flags & Protocol::ConfigureFlags::OmitMaterial) &&
                        !device.CreateTexture(T::RtMaterial, maxWidth, maxHeight, DXGI_FORMAT_R16_FLOAT, false))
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
                    if (world && !device.CreateTexture(T::RtGlassReflection, ssrW, ssrH, DXGI_FORMAT_R16G16B16A16_FLOAT, true))
                    {
                        device.ReleaseTexture(T::RtGlassReflection);
                        Log("DXR storefront reflection texture could not be created at %ux%u", ssrW, ssrH);
                    }
                    if (!(flags & Protocol::ConfigureFlags::OmitPreFog) &&
                        !device.CreateTexture(T::RtGlassSceneColor, maxWidth, maxHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, false))
                    {
                        device.ReleaseTexture(T::RtGlassSceneColor);
                        Log("DXR pre-fog scene colour texture could not be created at %ux%u", maxWidth, maxHeight);
                    }
                }
            }
            bool created = native;
            if (shared.ConfigureBackend == Protocol::Backend::DLSS && dlss.Available())
            {
                auto cmd = device.BeginImmediate();
                created = dlss.Create(cmd, width, height, outputWidth, outputHeight, shared.DLSSPreset, Log);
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

            if (flags & Protocol::ConfigureFlags::NeuralRendering)
            {
                bool createdNr = false;
                if (nr.Available())
                {
                    RenderScene::DX12::DlssNrControls nrControls{};
                    nrControls.intensity = shared.NeuralRendering.Intensity;
                    nrControls.style = shared.NeuralRendering.Style;
                    nrControls.localStructure = shared.NeuralRendering.LocalStructure;
                    nrControls.localTone = shared.NeuralRendering.LocalTone;
                    nrControls.skinStructure = shared.NeuralRendering.SkinStructure;
                    nrControls.useAutoMask = shared.NeuralRendering.UseAutoMask != 0;
                    nrControls.passes = shared.NeuralRendering.Passes;
                    nrControls.scale = shared.NeuralRendering.Scale;
                    nrControls.haloGuard = shared.NeuralRendering.HaloGuard;
                    nrControls.interleave = shared.NeuralRendering.Interleave != 0;
                    auto cmd = device.BeginImmediate();
                    createdNr = nr.Create(device.device.Get(), cmd,
                        device.Texture(T::Output), device.Texture(T::Depth), device.Texture(T::Motion),
                        outputWidth, outputHeight, nrControls, Log);
                    createdNr = device.SubmitImmediate() && createdNr;
                    if (!createdNr) nr.Release();
                }
                if (!createdNr)
                {
                    flags &= ~Protocol::ConfigureFlags::NeuralRendering;
                    shared.Flags = flags;
                }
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
                bool async = (flags & Protocol::ConfigureFlags::AsyncGeneration) != 0;
                bool createdFG = false;
                if ((flags & Protocol::ConfigureFlags::OwnInterpolation) && !(flags & Protocol::ConfigureFlags::AmdPacing))
                {
                    createdFG = fsr.CreateOwnInterpolation(maxWidth, maxHeight, outputWidth, outputHeight, hdr, eightBit);
                    if (!createdFG)
                    {
                        flags &= ~Protocol::ConfigureFlags::OwnInterpolation;
                        shared.Flags = flags;
                    }
                }
                if (!createdFG)
                {
                    createdFG = fsr.CreateFrameGeneration(maxWidth, maxHeight, outputWidth, outputHeight, hdr, eightBit, async);
                    if (!createdFG && async)
                    {
                        Log("Retrying frame generation on the direct queue");
                        flags &= ~Protocol::ConfigureFlags::AsyncGeneration;
                        shared.Flags = flags;
                        createdFG = fsr.CreateFrameGeneration(maxWidth, maxHeight, outputWidth, outputHeight, hdr, eightBit, false);
                    }
                }
                bool generation = createdFG &&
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
                    flags &= ~(Protocol::ConfigureFlags::FrameGeneration | Protocol::ConfigureFlags::EightBitFrames |
                        Protocol::ConfigureFlags::AsyncGeneration | Protocol::ConfigureFlags::OwnInterpolation);
                    shared.Flags = flags;
                }
            }

            // Reserve the SDK contexts and shared presentation textures
            // before allocating optional motion refinement and FSR masks.
            const bool needSpatialFallback = Protocol::FailedEvaluationOutput(device.cpuSync,width,height,outputWidth,outputHeight,
                dynamicResolution) == Protocol::EvaluationFallback::Scale;
            if (!inputs.Init(device, maxWidth, maxHeight, !native && (flags & Protocol::ConfigureFlags::EnhancedInputs) != 0,
                shared.ConfigureBackend == Protocol::Backend::FSR, needSpatialFallback,
                fsr.HasFrameGeneration()))
            {
                connection.Message("Could not create the upscaler input or fallback pipeline");
                return false;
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
                bool amd = generation && (flags & Protocol::ConfigureFlags::AmdPacing) && !fsr.IsOwnInterpolation();
                auto window = reinterpret_cast<HWND>(shared.PresentWindow);
                bool presenting = !device.wine && (hdr || eightBit) &&
                    (generation || device.CreateTexture(T::Present, outputWidth, outputHeight, format, false)) &&
                    device.CreateSharedFence(device.presentFence, device.presentFenceHandle);
                if (presenting && amd && !display.Configure(device.factory, device.device.Get(), window, outputWidth, outputHeight, format, hdr,
                    &fsr, device.queue.Get()))
                {
                    // Both chains need the same child window. A second
                    // window timeout could exhaust the Configure watchdog.
                    presenting = display.window != nullptr;
                    if (presenting) Log("AMD swap chain setup failed, trying helper pacing");
                    amd = false;
                }
                if (presenting && !amd)
                    presenting = display.Configure(device.factory, device.device.Get(), window, outputWidth, outputHeight, format, hdr);
                if (!amd)
                    flags &= ~Protocol::ConfigureFlags::AmdPacing;
                else if (presenting)
                    flags &= ~Protocol::ConfigureFlags::AsyncGeneration;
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

            uint64_t rayBytes = 0;
            for (size_t i = 0; i < static_cast<size_t>(T::Count); ++i)
            {
                shared.TextureSizes[i] = device.AllocationSize(static_cast<T>(i));
                if (Protocol::IsRayTracingTexture(static_cast<T>(i))) rayBytes += shared.TextureSizes[i];
                shared.TextureHandles[i] = 0;
                if (!device.textures[i].handle)
                    continue;
                if (!Duplicate(device.textures[i].handle, shared.TextureHandles[i]))
                    return false;
            }
            if (rayBytes)
                Log("DXR shared textures %.1f MiB at %ux%u, world reflections %u (excludes private UAVs)",
                    double(rayBytes) / 1048576.0, maxWidth, maxHeight, unsigned(world));
            shared.InputFenceHandle = shared.OutputFenceHandle = shared.PresentFenceHandle = 0;
            if (!device.wine && (!Duplicate(device.inputFenceHandle, shared.InputFenceHandle) || !Duplicate(device.outputFenceHandle, shared.OutputFenceHandle)))
                return false;
            if ((flags & Protocol::ConfigureFlags::HelperPresent) && !Duplicate(device.presentFenceHandle, shared.PresentFenceHandle))
                return false;

            backend = shared.ConfigureBackend;
            logFirstDxrEvaluate = (flags & Protocol::ConfigureFlags::RayTracingReflections) != 0;
            dxrStartup = logFirstDxrEvaluate ? DxrStartup::Compiling : DxrStartup::Ready;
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
            renderer.ReleaseRayTracing();
            gameScene.Reset();
        }

        bool Evaluate()
        {
            auto& shared = *connection.shared;
            if (backend == Protocol::Backend::None || (!device.cpuSync && (!device.inputFence || !device.outputFence)))
                return false;

            // A wait for scene uploads or the Evaluate allocator is already
            // ageing this pair. Keep the later Prepare time for diagnostics.
            const auto evaluateStart = FrameQpc();
            pairStart = shared.HudLess ? evaluateStart : 0;
            shared.Progress = Protocol::EvaluateStage::Scene;
            uint32_t sceneFrame = 0;
            if (!rayTracingFailed && (flags & Protocol::ConfigureFlags::RayTracingScene))
            {
                if (auto* packet = gameScene.Acquire(shared.GameProcessId))
                {
                    const bool newEpoch = capturedEpoch != packet->Frame.SceneEpoch;
                    sceneFrame = packet->Frame.FrameIndex;
                    if (newEpoch) shared.Progress = Protocol::EvaluateStage::SceneReset;
                    // Keep Scene::Build on the direct queue so it never contends with async fog
                    // on device.compute.queue or races with single-buffered scene upload heaps.
                    auto* sceneQueue = device.queue.Get();
                    auto* waitFence = device.cpuSync ? nullptr : device.FrameFence();
                    const uint64_t waitVal = device.cpuSync ? 0ull : device.direct.lastSignal;
                    const bool reportMemory = newEpoch && renderer.SceneFence();
                    const bool queryMemory = reportMemory ||
                        (packet->Serial != packet->SeenSerial && renderer.NeedsReleaseBudget(packet->MotionOnly != 0));
                    const bool available = renderer.Update(*packet,device.device.Get(),sceneQueue,Log,
                        dxrStartup == DxrStartup::Compiling,waitFence,waitVal,
                        queryMemory ? device.ReportVideoMemory(reportMemory) : 0);
                    if (newEpoch) shared.Progress = Protocol::EvaluateStage::Scene;
                    capturedEpoch = packet->Frame.SceneEpoch;
                    if (!available) ReleaseFailedRayTracing();
                }
            }

            using T = Protocol::Texture;
            FrameParams frame;
            frame.width = dynamicResolution ? shared.RenderWidth : width;
            frame.height = dynamicResolution ? shared.RenderHeight : height;
            const RenderScene::RenderDimensions allocation{ maxWidth, maxHeight };
            RequireGpu(allocation.Contains(frame.width, frame.height), "render dimensions");
            frame.outputWidth = outputWidth;
            frame.outputHeight = outputHeight;
            frame.jitterX = shared.JitterX;
            frame.jitterY = shared.JitterY;
            // Keep the SDK projection jitter separate from the source
            // raster origin used by motion and lighting reprojection.
            frame.rasterOffsetX = GtaIV::D3D9Raster::Offset(frame.jitterX);
            frame.rasterOffsetY = GtaIV::D3D9Raster::Offset(frame.jitterY);
            frame.motionScaleX = shared.MotionScaleX;
            frame.motionScaleY = shared.MotionScaleY;
            frame.cameraNear = shared.CameraNear;
            frame.cameraFar = shared.CameraFar;
            frame.cameraFovY = shared.CameraFovY;
            // The enhanced input history and Generate response need the
            // same cut as the SDK, even before recording its descriptors.
            const auto timing = RenderScene::ResolveTemporalTiming(shared.FrameTimeMs, shared.Reset != 0);
            frame.frameTimeMs = timing.milliseconds;
            frame.sharpness = shared.Sharpness;
            frame.reset = timing.reset;
            frame.reactive = shared.HasReactive != 0 && device.Texture(T::Reactive);
            frame.frameId = shared.FrameId;
            frame.partialMotion = (shared.Flags & Protocol::EvaluateFlags::PartialMotion) != 0;

            const auto* rtFrame = renderer.Frame();
            const bool runDxr = !rayTracingFailed && (flags & Protocol::ConfigureFlags::RayTracingReflections) != 0 &&
                rtFrame && renderer.Ready() &&
                (!(rtFrame->Flags & RayTracingSceneProtocol::ReflectionFlags::Reflections) || device.Texture(T::RtReflection)) &&
                device.Texture(T::RtNormal) && device.Texture(T::RtSpecular);
            const bool dxrFrame = runDxr &&
                (rtFrame->Flags & RayTracingSceneProtocol::ReflectionFlags::Enabled);
            const bool logDxrEvaluate = logFirstDxrEvaluate && dxrFrame;
            if (logDxrEvaluate) Log("DXR first scene ready for frame %llu, recording inputs", frame.frameId);
            shared.Progress = Protocol::EvaluateStage::BeginFrame;
            const auto beginFrameStart = FrameQpc();
            const bool native = backend == Protocol::Backend::Native;
            const bool sideOutputs = native && shared.NativeSideOutputs;
            RenderScene::DX12::Result rendered;
            RenderScene::ScreenSubmission screenSubmission;
            const bool enhance = inputs.PrepareInputs(device);
            namespace F = RayTracingSceneProtocol::ReflectionFlags;
            auto* material = dxrFrame && shared.HasRtMaterial ? device.Texture(T::RtMaterial) : nullptr;
            auto* environment = dxrFrame && RenderScene::ScreenGuides::UseEnvironment(
                rtFrame->Flags, shared.Environment[3]) ? device.Texture(T::RtEnvironment) : nullptr;
            const bool stageInputs = environment && device.compute.queue && !device.fog.failed &&
                (rtFrame->Flags & F::Probes) && !(rtFrame->Fx.DisabledOptimizations & RenderScene::PerfDisable::AsyncFog);
            auto cmd = device.BeginFrame(Device::Work::Evaluate,shared.TimingFrameId,false,stageInputs);
            const UINT evaluateSlot = device.direct.frame;
            device.Stamp(cmd);
            shared.Progress = Protocol::EvaluateStage::Lighting;
            const auto reflectionsStart = FrameQpc();
            // Specular stays readable through reflection motion refinement.
            // PrepareInputs keeps any allocated transparency SRV bound between frames.
            // Async fog can replace cmd between these two transitions.
            const auto transitionFrame = [&](bool toUse)
            {
                // No SDK or trace reads these inputs during native startup.
                // The direct color copy below starts in COMMON.
                if (native && !dxrFrame && !shared.HudLess) return;
                device.Transition(cmd, toUse, { T::Color, T::Depth, T::Motion, T::Output,
                    { T::Reactive, frame.reactive || enhance }, { T::RtSpecular, dxrFrame } });
            };
            transitionFrame(true);
            if (dxrFrame)
            {
                const auto features = rtFrame->Flags;
                auto glass = (features & F::Storefronts) && renderer.HasStorefronts() ? device.Texture(T::RtGlassReflection) : nullptr;
                RenderScene::DX12::ScreenInputs screen{};
                screen.color = device.Texture(T::Color);
                screen.depth = device.Texture(T::Depth);
                screen.normal = device.Texture(T::RtNormal);
                screen.specular = device.Texture(T::RtSpecular);
                screen.ssr = (features & F::HasSsrMask) ? device.Texture(T::RtSsr) : nullptr;
                screen.glassColor = (features & F::HasGlassSceneColor) ? device.Texture(T::RtGlassSceneColor) : nullptr;
                screen.diffuse = (features & F::HasDiffuse) ? device.Texture(T::RtDiffuse) : nullptr;
                screen.material = material;
                screen.water = rtFrame->Water ? device.Texture(T::RtWater) : nullptr;
                screen.environment = environment;
                screen.environmentView = shared.Environment;
                if (screen.material) screen.verticalFinish = RayTracingSceneProtocol::WindowFinish;
                // deferred_lighting PS6/8/14/16 square the range twice,
                // subtract 0.1 and normalize the remaining 0.9.
                screen.quarticLights = true;
                screen.motion = device.Texture(T::Motion);
                screen.partialMotion = frame.partialMotion;
                screen.reactive = frame.reactive ? device.Texture(T::Reactive) : nullptr;
                RenderScene::DX12::Targets targets{frame.width,frame.height,
                    native ? device.Texture(T::Output) : nullptr,device.Texture(T::RtReflection),glass,enhance};
                // Configure invalidates history before replacing this
                // persistent UAV. CopyFromUav leaves its contents intact.
                targets.glassHistoryAvailable = glass != nullptr;
                targets.additiveSky = true;
                const auto transition = [&](bool toUse)
                {
                    device.Transition(cmd, toUse, {
                        T::RtNormal, T::RtReflection,
                        { T::RtSsr, screen.ssr != nullptr }, { T::RtGlassReflection, glass != nullptr },
                        { T::RtGlassSceneColor, screen.glassColor != nullptr }, { T::RtDiffuse, screen.diffuse != nullptr },
                        { T::RtMaterial, screen.material != nullptr }, { T::RtWater, screen.water != nullptr },
                        { T::RtEnvironment, screen.environment != nullptr }
                    });
                };
                transition(true);
                if (device.stagedInputs) cmd = device.OpenFrameList();
                device.MarkStage(cmd, GpuStage::DxrRender, frame.frameId);
                rendered = renderer.Render(cmd,evaluateSlot,targets,Log,
                    screen,device.compute.queue ? &device.fog : nullptr,&screenSubmission);
                frame.litColor = rendered.color;
                if (frame.litColor)
                    frame.sunShadow = RenderScene::SunShadowInput::From(*rtFrame,screenSubmission.TemporalInputFlags(),frame.partialMotion);
                transition(false);
            }
            const bool generationRequested = fsr.HasFrameGeneration() && shared.HudLess;
            if (dxrFrame && generationRequested && !device.fog.pending && !device.cpuSync)
                cmd = device.SplitFrameList(cmd);
            if (generationRequested && !frame.partialMotion && !frame.reset)
            {
                frame.caster = shared.Caster;
                if (frame.caster.hint.Active() && dxrFrame && rtFrame && rtFrame->SunIntensity > 0.05f)
                {
                    const auto& sun = rtFrame->SunDirection;
                    const float sunLen2 = sun[0] * sun[0] + sun[1] * sun[1] + sun[2] * sun[2];
                    if (sunLen2 > 1e-4f && sun[2] > 0.02f)
                    {
                        const float invLen = 1.0f / std::sqrt(sunLen2);
                        const float sx = sun[0] * invLen, sy = sun[1] * invLen, sz = sun[2] * invLen;
                        frame.casterSunView[0] = sx * shared.CameraRight[0] + sy * shared.CameraRight[1] + sz * shared.CameraRight[2];
                        frame.casterSunView[1] = -(sx * shared.CameraUp[0] + sy * shared.CameraUp[1] + sz * shared.CameraUp[2]);
                        frame.casterSunView[2] = sx * shared.CameraForward[0] + sy * shared.CameraForward[1] + sz * shared.CameraForward[2];
                        frame.casterSunView[3] = frame.caster.hint.centre[3] >= 10.0f ? 2.8f : 1.2f;
                    }
                }
            }
            if (enhance)
            {
                device.MarkStage(cmd, GpuStage::UpscaleInputs, frame.frameId);
                inputs.Dispatch(device, cmd, frame, rendered.reflectionMotion, rtFrame, generationRequested);
            }
            device.Stamp(cmd);
            if (logDxrEvaluate) Log("DXR first Evaluate: inputs recorded, starting backend dispatch");
            // ScreenSerial is published only after SubmitFrame. Keep the
            // handoff alive through the SDK while the original list exists.
            const bool pendingScreen = screenSubmission.packet && screenSubmission.serial;
            shared.Progress = pendingScreen ? Protocol::EvaluateStage::BackendWithScreen : Protocol::EvaluateStage::Backend;
            const auto upscalerStart = FrameQpc();
            bool evaluated = true;
            if (!native)
            {
                device.MarkStage(cmd, GpuStage::Upscaler, frame.frameId);
                evaluated = backend == Protocol::Backend::DLSS ?
                    dlss.Evaluate(cmd, frame.ForUpscale(device), Log) : fsr.Evaluate(cmd, device, frame);
            }
            if (evaluated && nr.Ready() && (!native || frame.litColor))
            {
                device.MarkStage(cmd, GpuStage::NeuralRendering, frame.frameId);
                RenderScene::DX12::DlssNrControls nrControls{};
                nrControls.intensity = shared.NeuralRendering.Intensity;
                nrControls.style = shared.NeuralRendering.Style;
                nrControls.localStructure = shared.NeuralRendering.LocalStructure;
                nrControls.localTone = shared.NeuralRendering.LocalTone;
                nrControls.skinStructure = shared.NeuralRendering.SkinStructure;
                nrControls.useAutoMask = shared.NeuralRendering.UseAutoMask != 0;
                nrControls.passes = shared.NeuralRendering.Passes;
                nrControls.scale = shared.NeuralRendering.Scale;
                nrControls.haloGuard = shared.NeuralRendering.HaloGuard;
                nrControls.interleave = shared.NeuralRendering.Interleave != 0;
                // Pass raw undilated T::Motion so DLSSNR-AMD's own depth-guided
                // motion sampling doesn't double-dilate foreground car/ped edges
                // into the background (which causes trailing halos).
                nr.Evaluate(cmd, device.Texture(T::Output), device.Texture(T::Depth), device.Texture(T::Motion),
                    frame.width, frame.height, frame.motionScaleX, frame.motionScaleY,
                    frame.reset, nrControls, Log);
            }
            device.Stamp(cmd);
            // A failed preparation leaves the upscaled frame: Generate of this frame fails instead
            // Recorded into the same command list, which is not executed when the upscaler failed
            const bool prepareGeneration = evaluated && generationRequested;
            if (prepareGeneration)
            {
                generationStats.prepareGaps += preparation.frameId != 0 &&
                    !RenderScene::ConsecutiveFrames(preparation.frameId, frame.frameId);
                preparation.Begin(frame.frameId, frame.reset || shared.GenerateReset != 0 || PairExpired(pairStart));
                const bool sharedMotion = frame.motion != nullptr;
                device.MarkStage(cmd, GpuStage::ShadowMotion, frame.frameId);
                const bool refined = inputs.RefineShadowMotion(device, cmd, frame, dxrFrame ? rtFrame : nullptr, preparation.reset);
                // Track gaps without enabling per-frame timestamp tracing.
                // A dedicated dispatch with no output motion only seeded history.
                generationStats.sunFrames += frame.sunShadow.present;
                generationStats.partialSun += frame.sunShadow.present && frame.partialMotion;
                generationStats.shadowEligible += frame.TracksShadow();
                generationStats.casterFrames += frame.caster.hint.Active();
                generationStats.rasterSearches += refined && frame.motion && !frame.sunShadow.present;
                generationStats.shadowSearches += refined && frame.motion;
                generationStats.shadowSeeds += refined && !frame.motion;
                auto& trace = device.current->trace[device.current->frame];
                if (trace.id)
                {
                    trace.sunPresent = frame.sunShadow.present;
                    trace.shadowEligible = frame.TracksShadow();
                    trace.partialMotion = frame.partialMotion;
                    if (refined)
                    {
                        trace.shadowPass = sharedMotion ? "shared" : frame.motion ? "dedicated" : "seed";
                        device.Stamp(cmd);
                    }
                }
                device.MarkStage(cmd, GpuStage::FrameGenPrepare, frame.frameId);
                preparation.ready = fsr.PrepareFrame(cmd, device, frame.ForGeneration(device, shared, preparation.reset));
                if (fsr.IsOwnInterpolation() && fsr.OwnFailed()) evaluated = false;
                device.Stamp(cmd);
                ++generationStats.prepares;
                generationStats.prepareFailed += !preparation.ready;
                generationStats.prepareResets += preparation.reset;
            }
            else
            {
                inputs.SkipShadowMotion();
                preparation.Finish(false);
            }
            preparedAt = preparation.ready ? FrameQpc() : 0;
            RenderScene::DX12::TransitionCompute(cmd, false, frame.motion, frame.mask, frame.composition,
                native ? nullptr : frame.litColor);
            transitionFrame(false);

            // Native is configured at exactly the display extent. A failed
            // SDK recording can also preserve the scene without scaling.
            bool copyScene = native && !frame.litColor && !sideOutputs;
            if (!evaluated)
            {
                shared.Progress = Protocol::EvaluateStage::Backend;
                device.DiscardFrame(cmd, "discard evaluate");
                cmd = nullptr;
                frame.litColor = nullptr;
                frame.motion = nullptr;
                const auto fallback = Protocol::FailedEvaluationOutput(device.cpuSync,frame.width,frame.height,outputWidth,outputHeight);
                copyScene = fallback == Protocol::EvaluationFallback::Copy;
                if (fallback != Protocol::EvaluationFallback::Skip)
                {
                    // The game can already have an output wait queued.
                    cmd = device.BeginFrame(Device::Work::Evaluate);
                    if (!copyScene)
                    {
                        device.Transition(cmd, true, { T::Color, T::Output });
                        inputs.ScaleFallback(cmd, frame);
                        device.Transition(cmd, false, { T::Color, T::Output });
                    }
                }
            }
            if (copyScene) device.CopyToShared(cmd,T::Output,device.Texture(T::Color));
            if (cmd && device.wine)
            {
                device.MarkStage(cmd, GpuStage::CopyOutput, frame.frameId);
                if (!sideOutputs && !copyScene) device.CopyFromUav(cmd, T::Output);
                // Only the active render rectangle will be copied back by DXVK.
                const bool partial = frame.width != maxWidth || frame.height != maxHeight;
                const UINT w = partial ? frame.width : 0, h = partial ? frame.height : 0;
                if (evaluated && runDxr && rendered.reflectionWritten)
                    device.CopyFromUav(cmd,T::RtReflection,w,h);
                if (evaluated && rendered.glassWritten)
                    device.CopyFromUav(cmd,T::RtGlassReflection,w,h);
            }
            if (cmd) device.MarkStage(cmd, GpuStage::FrameDone, frame.frameId);

            if (logDxrEvaluate)
                Log("DXR first Evaluate: backend result %d, %s", int(evaluated), cmd ? "submitting frame" : "discarded frame");
            shared.Progress = pendingScreen && evaluated ?
                Protocol::EvaluateStage::SubmitWithScreen : Protocol::EvaluateStage::Submit;
            const auto submitStart = FrameQpc();
            // A CPU client copies only successful results. GPU clients
            // always need their fence advanced, including on SDK failure.
            if (!device.cpuSync)
                device.SubmitFrame(shared.WaitValue, shared.SignalValue, true);
            else if (evaluated)
                evaluated = device.SubmitFrameAndWait();
            // An SDK fallback can submit a fresh list without any of the
            // recorded DXR work. Only the original list owns screen effects.
            if (evaluated) screenSubmission.Publish();
            else if (dxrFrame) renderer.DiscardRecording(evaluateSlot);
            else renderer.InvalidateHistory();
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
            shared.Progress = dxrStartup != DxrStartup::Ready && shared.DXRAvailable
                ? Protocol::EvaluateStage::FinishWithoutScene : Protocol::EvaluateStage::Finish;
            const auto end = FrameQpc();
            const auto frequency = Win32FrameClock::Frequency();
            const bool slow = hitches.Record(frame.frameId,sceneFrame,frequency,
                {evaluateStart,beginFrameStart,reflectionsStart,upscalerStart,submitStart,end});
            static int64_t nextSlowLog = 0;
            if (logDxrEvaluate || (slow && end >= nextSlowLog))
            {
                if (logDxrEvaluate) logFirstDxrEvaluate = false;
                else nextSlowLog = end + frequency;
                const double ms = 1000.0/frequency;
                Log("%s Evaluate frame %llu: %.2f ms total (scene %.2f, begin frame %.2f, reflections %.2f, upscaler %.2f, submit%s %.2f), scene frame %u",
                    logDxrEvaluate ? "DXR first" : "Slow", frame.frameId, (end-evaluateStart)*ms, (beginFrameStart-evaluateStart)*ms,
                    (reflectionsStart-beginFrameStart)*ms, (upscalerStart-reflectionsStart)*ms, (submitStart-upscalerStart)*ms,
                    device.cpuSync ? " and wait" : "", (end-submitStart)*ms,sceneFrame);
                if (dxrFrame && dxrStartup != DxrStartup::Ready) device.ReportVideoMemory();
            }
            if (hitches.samples >= 300)
            {
                const auto& n = hitches.longest;
                Log("Evaluate CPU over %u frames: >=50 ms %u, >=100 ms %u, longest stage in slow frames "
                    "(scene %u, begin frame %u, reflections %u, upscaler %u, submit %u), slow peak %.2f ms frame %llu scene frame %u",
                    hitches.samples,hitches.slow,hitches.severe,n[0],n[1],n[2],n[3],n[4],
                    Win32FrameClock::Milliseconds(hitches.peakTicks),hitches.peakFrame,hitches.peakScene);
                hitches = {};
            }
            // Release() clears Failed(). Retire a failed DXR pass even if the upscaler also failed.
            if (runDxr && rendered.failed)
            {
                renderer.MarkFailed();
                ReleaseFailedRayTracing();
            }
            else if (!evaluated && runDxr)
            {
                RequireGpu(device.Flush(), "discarded reflection history");
                renderer.ReleaseRayTracingPasses();
            }
            return evaluated;
        }

        CpuInterval untilGenerate, untilPresent;
        RenderScene::EvaluateHitches hitches;
        int64_t pairStart = 0, preparedAt = 0;
        RenderScene::FramePreparation preparation;

        // What the frame generation was asked, logged every 300 Generate requests
        struct GenerationStats
        {
            uint32_t prepares = 0, prepareFailed = 0, prepareResets = 0, prepareGaps = 0;
            uint32_t generates = 0, unprepared = 0, resets = 0, failed = 0, gaps = 0;
            uint32_t casterFrames = 0, rasterSearches = 0;
            uint32_t sunFrames = 0, partialSun = 0, shadowEligible = 0, shadowSearches = 0, shadowSeeds = 0;
            uint64_t lastId = 0;
        } generationStats;

        // Each Prepare belongs to one frame and is consumed at most once,
        // including a Present that chooses to display only the rendered frame.
        bool ConsumePreparation()
        {
            return preparation.Consume(connection.shared->FrameId, connection.shared->GenerateReset != 0);
        }

        void RecordGeneration(const char* request, bool prepared, bool accepted)
        {
            const auto& shared = *connection.shared;
            auto& g = generationStats;
            ++g.generates;
            g.unprepared += !prepared;
            g.failed += prepared && !accepted;
            g.resets += prepared ? preparation.reset : shared.GenerateReset != 0;
            g.gaps += g.lastId != 0 && !RenderScene::ConsecutiveFrames(g.lastId, shared.FrameId);
            g.lastId = shared.FrameId;
            if (g.generates < 300) return;
            if (g.unprepared || g.failed || g.gaps || g.prepareFailed || g.prepareGaps || g.resets > 2)
                Log("Frame generation over %u %s: %u not prepared, %u reset, %u failed, %u with a gap in the frame numbers; "
                    "%u Prepare: %u failed, %u reset, %u with a gap",
                    g.generates, request, g.unprepared, g.resets, g.failed, g.gaps, g.prepares,
                    g.prepareFailed, g.prepareResets, g.prepareGaps);
            if (g.prepares)
                Log("Frame generation shadow motion over %u prepares, RT sun %u, partial sun motion %u, eligible %u, searches %u, seed-only dispatches %u, moving caster %u, raster searches %u",
                    g.prepares, g.sunFrames, g.partialSun, g.shadowEligible, g.shadowSearches, g.shadowSeeds,
                    g.casterFrames, g.rasterSearches);
            g = {};
            g.lastId = shared.FrameId;
        }

        bool RecordGenerationCommands(ID3D12GraphicsCommandList* cmd)
        {
            auto& shared = *connection.shared;
            // BeginFrame can block on this allocator after the host has
            // submitted a fresh request. Seed the SDK instead of blending
            // across that wait, including on the manual presentation path.
            if (preparation.ExpireBeforeDispatch(pairStart,FrameQpc(),Win32FrameClock::Frequency()))
                device.current->trace[device.current->frame].reset = true;
            // Publish the exact reset used to decide whether the shared
            // generated texture will be written.
            shared.GenerateReset = preparation.reset;
            using T = Protocol::Texture;
            device.Transition(cmd, true, { T::Present, T::Generated, T::HudLess });
            device.Stamp(cmd);
            const bool generated = fsr.GenerateFrame(cmd, device, shared.FrameId, preparation.reset, shared.MaxLuminance);
            device.Stamp(cmd);
            device.Transition(cmd, false, { T::Present, T::Generated, T::HudLess });
            return generated;
        }

        bool Generate()
        {
            auto& shared = *connection.shared;
            if (!fsr.HasFrameGeneration() || (!device.cpuSync && (!device.inputFence || !device.outputFence)))
                return false;

            const bool prepared = ConsumePreparation();
            if (prepared) untilGenerate.Record("Prepare to Generate request", preparedAt);
            // Even a rejected request must advance the shared output fence.
            auto cmd = device.BeginFrame(Device::Work::Generate, shared.TimingFrameId, preparation.reset);
            const bool generated = prepared && RecordGenerationCommands(cmd);
            if (generated && fsr.IsOwnInterpolation() && !fsr.LastGenerationHadFrame)
                shared.GenerateReset = 1;
            if (generated && device.wine && Protocol::NeedsGeneratedOutput(shared.GenerateOutput, preparation.reset || shared.GenerateReset != 0))
                device.CopyFromUav(cmd, Protocol::Texture::Generated);
            bool accepted = generated;
            if (!device.cpuSync)
                device.SubmitFrame(shared.WaitValue, shared.SignalValue, generated);
            else if (generated)
                accepted = device.SubmitFrameAndWait();
            else
                device.DiscardFrame(cmd, "discard generation");
            RecordGeneration("Generate", prepared, accepted);
            return accepted;
        }

        // The display thread may first observe a failed Present after we have
        // acknowledged its job. Acknowledge the failure on the next job only
        // after every accepted input has a matching present fence signal.
        bool CheckPresentation()
        {
            if (!display.Failed()) return true;
            display.Stop();
            return false;
        }

        // Presentation: with PresentGenerate the frame between the one before and this one is generated first, on the
        // compute queue with FrameGenerationAsyncCompute; the present thread shows both
        bool Present()
        {
            auto& shared = *connection.shared;
            if (!display.Ready())
            {
                // Stop drains the display before unbinding its fences. A
                // late request must still unblock the game's next copy.
                if (device.inputFence && device.presentFence)
                {
                    RequireGpu(SUCCEEDED(device.queue->Wait(device.inputFence.Get(), shared.WaitValue)), "late present input");
                    RequireGpu(SUCCEEDED(device.queue->Signal(device.presentFence.Get(), shared.SignalValue)), "late present release");
                }
                return false;
            }

            Display::Job job;
            const bool prepared = ConsumePreparation();
            if (shared.PresentGenerate && prepared)
            {
                job.pairStart = pairStart;
                job.preparedAt = preparedAt;
                untilPresent.Record("Prepare to Present request", preparedAt);
            }
            job.reset = prepared ? preparation.reset : shared.GenerateReset != 0;
            job.inputValue = shared.WaitValue;
            job.presentValue = shared.SignalValue;
            job.syncInterval = std::min(shared.SyncInterval, 4u);
            job.delay = std::clamp(shared.PresentDelay, 0.0f, 1.0f);
            if (display.AmdPacing())
                return PresentAmd(job, prepared);
            bool ok = true;
            if (!display.Failed() && shared.PresentGenerate && fsr.HasFrameGeneration())
            {
                if (prepared)
                {
                    auto cmd = device.BeginFrame(Device::Work::Generate, shared.TimingFrameId, preparation.reset);
                    ok = RecordGenerationCommands(cmd);
                    job.reset = preparation.reset;
                    shared.GenerationAccepted = ok;
                    job.generatedValue = device.SubmitGenerated(shared.WaitValue, ok);
                    job.showGenerated = ok && (!fsr.IsOwnInterpolation() || fsr.LastGenerationHadFrame) && !job.reset;
                }
                RecordGeneration("Present", prepared, prepared && ok);
            }
            display.Post(job);
            preparation.Finish(shared.GenerationAccepted != 0);
            // A failed generation still presents the rendered frame (counted above)
            static uint32_t reported = 0;
            if (!ok && reported++ < 5)
                Log("Frame generation failed: the rendered frame alone");
            return CheckPresentation();
        }

        // AmdPacing: configured for this frame again, the last configuration before its Present, which generates the frame
        // before it when asked and prepared; shown here, so the next request waits for AMD's Present
        bool PresentAmd(const Display::Job& job, bool prepared)
        {
            auto& shared = *connection.shared;
            bool generate = shared.PresentGenerate && prepared;
            fsr.SetSwapChainFrame(job.reset, generate ? shared.MaxLuminance : 0.0f, job.pairStart);
            using T = Protocol::Texture;
            auto* hud = generate ? device.Texture(T::HudLess) : nullptr;
            bool configured = fsr.ConfigureGeneration(generate, shared.FrameId, hud);
            if (!configured && generate)
            {
                generate = false;
                configured = fsr.ConfigureGeneration(false, shared.FrameId, nullptr);
            }
            if (configured) display.ShowAmd(job, generate);
            else display.RejectAmd(job);
            // Missing callbacks break continuity without triggering the
            // host's two-second retry delay for actual dispatch failures.
            const auto dispatch = fsr.TakeDispatch();
            const bool accepted = generate && dispatch != GenerationDispatch::Failed;
            preparation.Finish(generate ? dispatch : GenerationDispatch::Skipped);
            shared.GenerationAccepted = accepted;
            if (generate) shared.GenerateReset = preparation.reset;
            if (shared.PresentGenerate) RecordGeneration("Present", prepared, accepted);
            return CheckPresentation();
        }

    public:
        int Run(const std::wstring& name)
        {
            if (!connection.Open(name))
                return 1;

            auto& shared = *connection.shared;
            gLog = _wfopen(shared.LogPath, L"w");
            SetUnhandledExceptionFilter(UnhandledCrashFilter);
            Log("GTAIV.EFLC.FusionFix upscaler helper started for process %u", shared.GameProcessId);

            // The game's GPU work waits for what this submits: a helper that gets the CPU late, behind the game's own
            // busy threads, holds up the frame and the game's next request alike. Its work is short and it sleeps between.
            bool raised = SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS) && SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
            Log("Priority %s", raised ? "raised: above normal, highest thread" : "could not be raised");

            LUID luid{ shared.AdapterLuidLow, shared.AdapterLuidHigh };
            if (!device.Create(luid))
            {
                connection.Message("D3D12 device could not be created on the game's adapter");
                connection.Respond(Protocol::Status::Failed, 0);
                return 2;
            }

            DXGI_ADAPTER_DESC1 adapterDesc{};
            device.adapter->GetDesc1(&adapterDesc);
            shared.LocalBudgetBytes = device.LocalVideoMemory().Budget;
            Log("Adapter: %ls, startup local budget %.1f MiB", adapterDesc.Description, shared.LocalBudgetBytes / 1048576.0);
            const bool radv = RenderScene::DX12::IsRadv(adapterDesc);
            renderer.SetAdapter(adapterDesc.VendorId, adapterDesc.DeviceId, radv, L"FusionFix", &shared.Trace);
            if (shared.Trace.compact) Log("DXR recovery: using compact reflection shading for this session");
            else if (radv) Log("RADV: using direct DXR reflection shading without material queues");

            // The runtimes are shipped in the game folder, next to vulkan.dll
            std::vector<std::wstring> searchPaths = { shared.GameDirectory, shared.PluginsDirectory };
            std::string dlssMessage;
            std::string fsrMessage;
            if (adapterDesc.VendorId == 0x10DE)
                dlss.Init(device.device.Get(), searchPaths, shared.PluginsDirectory, dlssMessage);
            else
                dlssMessage = "DLSS is not available: not an NVIDIA GPU";
            fsr.Init(device.device.Get(), searchPaths, fsrMessage);
            auto isRdna3 = [](const DXGI_ADAPTER_DESC1& desc) -> bool
            {
                if (desc.VendorId != 0x1002) return false;
                switch (desc.DeviceId)
                {
                case 0x7448: case 0x744C: case 0x745E: case 0x7460: case 0x7461:
                case 0x7470: case 0x747E: case 0x7480: case 0x7483: case 0x7489:
                case 0x15BF: case 0x15C8: case 0x150E: case 0x1586:
                    return true;
                default: break;
                }
                const std::wstring_view name(desc.Description);
                return name.find(L"NAVI31") != std::wstring_view::npos ||
                    name.find(L"NAVI32") != std::wstring_view::npos ||
                    name.find(L"NAVI33") != std::wstring_view::npos ||
                    name.find(L"GFX11") != std::wstring_view::npos;
            };
            std::string nrMessage;
            nr.Init(searchPaths, nrMessage, radv && isRdna3(adapterDesc));

            Log("%s", dlssMessage.c_str());
            Log("%s", fsrMessage.c_str());
            Log("%s", nrMessage.c_str());
            D3D12_FEATURE_DATA_D3D12_OPTIONS5 options{};
            shared.DXRAvailable = SUCCEEDED(device.device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options, sizeof(options))) &&
                options.RaytracingTier >= D3D12_RAYTRACING_TIER_1_1;
            Log("Native DXR 1.1 available: %u", shared.DXRAvailable);
            shared.DLSSAvailable = dlss.Available();
            shared.FSRAvailable = fsr.available;
            shared.FrameGenerationAvailable = Protocol::CanOfferFrameGeneration(dlss.Available(), fsr.available,
                fsr.frameGenerationAvailable);
            connection.Message("%s; %s", dlssMessage.c_str(), fsrMessage.c_str());
            connection.Respond(Protocol::Status::Ok, 0);

            HANDLE handles[] = { connection.request, connection.game };
            uint32_t handled = 0;
            while (true)
            {
                // A delayed event can arrive after the serial was picked up
                // on timeout. Never submit the same command or signal twice.
                const auto wait = WaitForMultipleObjects(2, handles, FALSE, 50);
                if (wait != WAIT_OBJECT_0 && wait != WAIT_TIMEOUT)
                    break;

                // DXVK can stop sending frames before a background PSO returns.
                // Capture DRED even when no further queue submission is attempted.
                if (wait == WAIT_TIMEOUT && device.device)
                    RequireGpu(SUCCEEDED(device.device->GetDeviceRemovedReason()), "idle device check");

                const auto serial = shared.ReadRequest();
                if (serial == handled) continue;
                handled = serial;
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
                    // Both histories are recorded before submission. A failed
                    // Evaluate must not publish either one to the next frame.
                    if (!ok)
                    {
                        preparation = {};
                        inputs.DiscardHistory();
                    }
                    shared.Prepared = preparation.ready ? 1u : 0u;
                    if (preparation.ready) shared.GenerateReset = preparation.reset;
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
                    preparation.Finish(ok);
                    static uint32_t generated = 0, failed = 0;
                    if (ok && generated++ == 0)
                        Log("First frame generated");
                    if (!ok && failed++ < 5)
                        Log("Generate failed");
                    break;
                }
                case Protocol::Command::Present:
                {
                    shared.GenerationAccepted = 0;
                    ok = Present();
                    if (!ok) preparation.Finish(false);
                    static uint32_t failed = 0;
                    if (!ok && failed++ < 5)
                        Log("Present failed");
                    break;
                }
                case Protocol::Command::Hide:
                    preparation = {};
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
            nr.Shutdown();
            fsr.Shutdown();
            inputs = {};
            device.ReleaseTextures();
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
