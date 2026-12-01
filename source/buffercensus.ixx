module;

#include <common.hxx>
#include "FusionLog.hpp"
#include <atomic>

export module buffercensus;

import common;
import comvars;
import vtablepatch;

// Which pool and usage the game makes its vertex and index buffers with, and how often each kind is locked and with
// which flags. Tells whether the world's geometry can be read on the CPU (managed or system memory, or written once
// into a static default buffer that a copy at Unlock could keep), for a scene handed to a ray tracer.
// BufferCensusLog = 1 in [DEBUG]; written to GTAIV.EFLC.FusionFix.BufferCensus.log every 10 s while something changed.
namespace BufferCensus
{
    // Kind of buffer: pool (default, managed, system memory, other) x dynamic usage
    constexpr unsigned Kinds = 8;

    unsigned KindOf(D3DPOOL pool, DWORD usage)
    {
        const unsigned poolIndex = pool == D3DPOOL_DEFAULT ? 0u : pool == D3DPOOL_MANAGED ? 1u : pool == D3DPOOL_SYSTEMMEM ? 2u : 3u;
        return poolIndex * 2 + ((usage & D3DUSAGE_DYNAMIC) ? 1u : 0u);
    }

    const char* KindName(unsigned kind)
    {
        static const char* names[Kinds] = { "default", "default-dynamic", "managed", "managed-dynamic", "sysmem",
            "sysmem-dynamic", "other", "other-dynamic" };
        return names[kind];
    }

    struct Counters
    {
        std::atomic<uint32_t> created[Kinds]{};
        std::atomic<uint64_t> bytes[Kinds]{};
        std::atomic<uint32_t> largest[Kinds]{};
        std::atomic<uint32_t> writeOnly[Kinds]{};
        std::atomic<uint32_t> locks[Kinds]{};
        std::atomic<uint32_t> readOnlyLocks[Kinds]{};
        std::atomic<uint32_t> discardLocks[Kinds]{};
        std::atomic<uint32_t> noOverwriteLocks[Kinds]{};
        std::atomic<uint32_t> partialLocks[Kinds]{};   // a range, not the whole buffer
    };

    Counters Vertex;
    Counters Index;
    std::atomic<uint32_t> Changes = 0;
    std::atomic<uint32_t> FvfBuffers = 0;
    uint32_t LoggedChanges = 0;
    ULONGLONG LastLog = 0;
    bool bEnabled = false;

    void Created(Counters& counters, D3DPOOL pool, DWORD usage, UINT length)
    {
        const unsigned kind = KindOf(pool, usage);
        counters.created[kind].fetch_add(1, std::memory_order_relaxed);
        counters.bytes[kind].fetch_add(length, std::memory_order_relaxed);
        uint32_t largest = counters.largest[kind].load(std::memory_order_relaxed);
        while (length > largest && !counters.largest[kind].compare_exchange_weak(largest, length, std::memory_order_relaxed)) {}
        if (usage & D3DUSAGE_WRITEONLY)
            counters.writeOnly[kind].fetch_add(1, std::memory_order_relaxed);
        Changes.fetch_add(1, std::memory_order_relaxed);
    }

    void Locked(Counters& counters, D3DPOOL pool, DWORD usage, UINT offset, UINT size, UINT length, DWORD flags)
    {
        const unsigned kind = KindOf(pool, usage);
        counters.locks[kind].fetch_add(1, std::memory_order_relaxed);
        if (flags & D3DLOCK_READONLY)
            counters.readOnlyLocks[kind].fetch_add(1, std::memory_order_relaxed);
        if (flags & D3DLOCK_DISCARD)
            counters.discardLocks[kind].fetch_add(1, std::memory_order_relaxed);
        if (flags & D3DLOCK_NOOVERWRITE)
            counters.noOverwriteLocks[kind].fetch_add(1, std::memory_order_relaxed);
        if (offset != 0 || (size != 0 && size < length))
            counters.partialLocks[kind].fetch_add(1, std::memory_order_relaxed);
        // Dynamic buffers are locked every frame: counting them as a change would log every 10 s for good
        if (!(usage & D3DUSAGE_DYNAMIC))
            Changes.fetch_add(1, std::memory_order_relaxed);
    }

    using CreateVertexBufferFn = HRESULT(__stdcall*)(IDirect3DDevice9*, UINT, DWORD, DWORD, D3DPOOL, IDirect3DVertexBuffer9**, HANDLE*);
    using CreateIndexBufferFn = HRESULT(__stdcall*)(IDirect3DDevice9*, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DIndexBuffer9**, HANDLE*);
    using LockFn = HRESULT(__stdcall*)(void*, UINT, UINT, void**, DWORD);

    CreateVertexBufferFn RealCreateVertexBuffer = nullptr;
    CreateIndexBufferFn RealCreateIndexBuffer = nullptr;
    LockFn RealLockVertex = nullptr;
    LockFn RealLockIndex = nullptr;

    // Lock is entry 11 of both buffer classes: IUnknown 3, IDirect3DResource9 8
    constexpr int LockEntry = 11;

    HRESULT __stdcall LockVertex(void* buffer, UINT offset, UINT size, void** data, DWORD flags)
    {
        D3DVERTEXBUFFER_DESC desc;
        if (SUCCEEDED(static_cast<IDirect3DVertexBuffer9*>(buffer)->GetDesc(&desc)))
            Locked(Vertex, desc.Pool, desc.Usage, offset, size, desc.Size, flags);
        return RealLockVertex(buffer, offset, size, data, flags);
    }

    HRESULT __stdcall LockIndex(void* buffer, UINT offset, UINT size, void** data, DWORD flags)
    {
        D3DINDEXBUFFER_DESC desc;
        if (SUCCEEDED(static_cast<IDirect3DIndexBuffer9*>(buffer)->GetDesc(&desc)))
            Locked(Index, desc.Pool, desc.Usage, offset, size, desc.Size, flags);
        return RealLockIndex(buffer, offset, size, data, flags);
    }

    // The runtime (d3d9.dll, DXVK or D3D9On12) shares one vtable among all buffers of a class: taken from the first one
    // made. Locks before it are not counted.
    std::atomic<void**> VertexTable = nullptr;
    std::atomic<void**> IndexTable = nullptr;
    std::mutex TableMutex;

    HRESULT __stdcall CreateVertexBuffer(IDirect3DDevice9* device, UINT length, DWORD usage, DWORD fvf, D3DPOOL pool,
        IDirect3DVertexBuffer9** buffer, HANDLE* shared)
    {
        auto hr = RealCreateVertexBuffer(device, length, usage, fvf, pool, buffer, shared);
        if (SUCCEEDED(hr) && buffer && *buffer)
        {
            Created(Vertex, pool, usage, length);
            if (fvf)
                FvfBuffers.fetch_add(1, std::memory_order_relaxed);
            if (!VertexTable.load(std::memory_order_acquire))
            {
                std::lock_guard lock(TableMutex);
                if (!VertexTable.load(std::memory_order_relaxed))
                {
                    auto table = *reinterpret_cast<void***>(*buffer);
                    PatchVTable(table, LockEntry, RealLockVertex, &LockVertex);
                    VertexTable.store(table, std::memory_order_release);
                    FusionLog::Write("BufferCensus", "Hook", "vertex buffer Lock hooked\n");
                }
            }
        }
        return hr;
    }

    HRESULT __stdcall CreateIndexBuffer(IDirect3DDevice9* device, UINT length, DWORD usage, D3DFORMAT format, D3DPOOL pool,
        IDirect3DIndexBuffer9** buffer, HANDLE* shared)
    {
        auto hr = RealCreateIndexBuffer(device, length, usage, format, pool, buffer, shared);
        if (SUCCEEDED(hr) && buffer && *buffer)
        {
            Created(Index, pool, usage, length);
            if (!IndexTable.load(std::memory_order_acquire))
            {
                std::lock_guard lock(TableMutex);
                if (!IndexTable.load(std::memory_order_relaxed))
                {
                    auto table = *reinterpret_cast<void***>(*buffer);
                    PatchVTable(table, LockEntry, RealLockIndex, &LockIndex);
                    IndexTable.store(table, std::memory_order_release);
                    FusionLog::Write("BufferCensus", "Hook", "index buffer Lock hooked\n");
                }
            }
        }
        return hr;
    }

    void LogCounters(const char* name, Counters& counters)
    {
        for (unsigned kind = 0; kind < Kinds; ++kind)
        {
            const uint32_t created = counters.created[kind].load(std::memory_order_relaxed);
            const uint32_t locks = counters.locks[kind].load(std::memory_order_relaxed);
            if (!created && !locks)
                continue;
            FusionLog::Write("BufferCensus", name,
                "%-15s created %u, %.1f MB, largest %u KB, write-only %u | locks %u: read-only %u, discard %u, no-overwrite %u, a range %u\n",
                KindName(kind), created, double(counters.bytes[kind].load(std::memory_order_relaxed)) / (1024.0 * 1024.0),
                counters.largest[kind].load(std::memory_order_relaxed) / 1024, counters.writeOnly[kind].load(std::memory_order_relaxed),
                locks, counters.readOnlyLocks[kind].load(std::memory_order_relaxed),
                counters.discardLocks[kind].load(std::memory_order_relaxed),
                counters.noOverwriteLocks[kind].load(std::memory_order_relaxed),
                counters.partialLocks[kind].load(std::memory_order_relaxed));
        }
    }

    void Tick()
    {
        const ULONGLONG now = GetTickCount64();
        if (now - LastLog < 10000)
            return;
        LastLog = now;
        const uint32_t current = Changes.load(std::memory_order_relaxed);
        if (current == LoggedChanges)
            return;
        LoggedChanges = current;
        LogCounters("Vertex", Vertex);
        LogCounters("Index", Index);
        FusionLog::Write("BufferCensus", "Vertex", "with an FVF: %u\n", FvfBuffers.load(std::memory_order_relaxed));
    }

    void (*PreviousOnDeviceStored)(IDirect3DDevice9*) = nullptr;

    void Install(IDirect3DDevice9* device)
    {
        if (PreviousOnDeviceStored)
            PreviousOnDeviceStored(device);
        static const bool enabled = [] { CIniReader iniReader(""); return iniReader.ReadInteger("DEBUG", "BufferCensusLog", 0) != 0; }();
        if (!enabled)
            return;
        auto vtable = *reinterpret_cast<void***>(device);
        PatchVTable(vtable, 26, RealCreateVertexBuffer, &CreateVertexBuffer);
        PatchVTable(vtable, 27, RealCreateIndexBuffer, &CreateIndexBuffer);
        if (!bEnabled)
        {
            bEnabled = true;
            FusionLog::Write("BufferCensus", "Hook", "buffer creation hooked on the device\n");
        }
    }
}

class BufferCensusFeature
{
public:
    BufferCensusFeature()
    {
        // Chained: other features take this callback too, in whatever order the modules are made
        BufferCensus::PreviousOnDeviceStored = RageDirect3DDevice9::OnDeviceStored;
        RageDirect3DDevice9::OnDeviceStored = &BufferCensus::Install;

        FusionFix::onEndScene() += []()
        {
            if (BufferCensus::bEnabled)
                BufferCensus::Tick();
        };
    }
} BufferCensusFeature;
